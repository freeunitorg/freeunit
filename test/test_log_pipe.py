"""A log that is a pipe gets a larger one, so a slow reader loses less (#1273)."""

import fcntl
import json
import os
import signal
import subprocess
import sys
from pathlib import Path

import pytest

from unit.http import HTTP1
from unit.option import option
from unit.unitd import Unitd

# The Python names of these exist since 3.10.
F_SETPIPE_SZ = 1031
F_GETPIPE_SZ = 1032
SIZE = 1024 * 1024

client = HTTP1()


def can_grow():
    """Whether a new pipe is smaller than 1 MB and the system lets it grow.
    With pages of 64 KB it has 1 MB at once.  And the system can refuse to
    make it larger for the limits of the user: then unitd keeps the size."""

    fds = os.pipe()

    try:
        return (
            fcntl.fcntl(fds[1], F_GETPIPE_SZ) < SIZE
            and fcntl.fcntl(fds[1], F_SETPIPE_SZ, SIZE) >= SIZE
        )

    except OSError:
        return False

    finally:
        for fd in fds:
            os.close(fd)


pytestmark = pytest.mark.skipif(
    not sys.platform.startswith('linux') or not can_grow(),
    reason='needs a pipe that can grow to 1 MB',
)


def pipe(path):
    os.mkfifo(path, 0o666)
    os.chmod(path, 0o666)

    return os.open(path, os.O_RDONLY | os.O_NONBLOCK)


def size(fd):
    return fcntl.fcntl(fd, F_GETPIPE_SZ)


@pytest.fixture
def unitd():
    instance = Unitd()

    version = subprocess.run(
        [instance.unitd, '--version'], capture_output=True, text=True
    )
    options = version.stdout + version.stderr
    instance.debug = '--debug' in options

    # A read of the pipe by its name would never end.
    instance.read_log = lambda: 'the log is a pipe'
    instance.access = f'{instance.dir}/access.log'
    instance.fds = {
        'log': pipe(instance.log),
        'access': pipe(instance.access),
    }

    Path(instance.state).mkdir()
    Path(f'{instance.state}/conf.json').write_text(
        json.dumps(
            {
                **instance.returning(204),
                "access_log": {
                    "path": instance.access,
                    "format": f"$request_line {'x' * 180}",
                },
            }
        ),
        encoding='utf-8',
    )

    instance.start()
    instance.applied()

    yield instance

    for fd in instance.fds.values():
        os.close(fd)

    instance.stop()


def test_log_pipe_size(unitd):
    assert size(unitd.fds['log']) == SIZE, 'main log'
    assert size(unitd.fds['access']) == SIZE, 'access log'


def test_log_pipe_size_reopen(unitd):
    for name, path in (('log', unitd.log), ('access', unitd.access)):
        os.rename(path, f'{path}.1')
        os.close(unitd.fds[name])
        unitd.fds[name] = pipe(path)

    os.kill(unitd.process.pid, signal.SIGUSR1)

    for name, fd in unitd.fds.items():
        unitd.wait_for(lambda fd=fd: size(fd) == SIZE, f'{name} reopened')


# What print() to sys.stderr answered 503 with, when the pipe was full.
APP = """
import sys

def application(environ, start_response):
    print('x' * 1000, file=sys.stderr, flush=True)
    start_response('200 OK', [('Content-Length', '0')])
    return []
"""


def test_log_pipe_app_stderr(unitd):
    if 'python' not in option.available['modules']:
        pytest.skip('requires the Python module')

    if unitd.debug:
        pytest.skip('the debug log alone fills the pipe')

    path = Path(f'{unitd.dir}/app')
    path.mkdir()
    path.chmod(0o755)
    (path / 'wsgi.py').write_text(APP, encoding='utf-8')

    assert 'success' in client.put(
        url='/config/applications',
        sock_type='unix',
        addr=unitd.control,
        body=json.dumps(
            {
                "app": {
                    "type": "python",
                    "path": str(path),
                    "module": "wsgi",
                    # Unbuffered, print() drops the text in silence.
                    "environment": {"PYTHONUNBUFFERED": ""},
                }
            }
        ),
    )['body']
    assert 'success' in client.put(
        url='/config/routes',
        sock_type='unix',
        addr=unitd.control,
        body=json.dumps([{"action": {"pass": "applications/app"}}]),
    )['body']

    # Nobody reads the main log, and 400 KB do not fit in the pipe a system
    # gives by default: 64 KB with pages of 4 KB, 256 KB with pages of 16 KB.
    for i in range(400):
        assert unitd.get()['status'] == 200, f'request {i}'
