"""SIGUSR1 leaves the "stderr" file of an application alone.

The option works only when unitd is a daemon, so the test starts its own.
"""

import json
import os
import shutil
import signal
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

from unit.http import HTTP1
from unit.option import option
from unit.utils import public_dir

prerequisites = {'modules': {'python': 'any'}}

client = HTTP1()


def wait_for(predicate, what):
    for _ in range(100):
        if predicate():
            return

        time.sleep(0.1)

    pytest.fail(what)


def read(path):
    return Path(path).read_text(encoding='utf-8', errors='replace')


def alive(pid):
    try:
        stat = Path(f'/proc/{pid}/stat').read_text(encoding='utf-8')
    except (FileNotFoundError, ProcessLookupError):
        return False

    # Nobody may reap the daemon in a container: a zombie is gone too.
    return stat.rpartition(')')[2].split()[0] != 'Z'


@pytest.fixture
def daemon():
    tmp = tempfile.mkdtemp(prefix='unit-test-stderr-')
    Path(f'{tmp}/state').mkdir()
    public_dir(tmp)

    builddir = f'{option.current_dir}/build'

    env = os.environ.copy()
    pythonhome = env.pop('UNIT_PYTHONHOME', None)
    if pythonhome:
        env['PYTHONHOME'] = pythonhome

    subprocess.run(
        [
            f'{builddir}/sbin/unitd',
            '--modulesdir',
            f'{builddir}/lib/unit/modules',
            '--statedir',
            f'{tmp}/state',
            '--pid',
            f'{tmp}/unit.pid',
            '--log',
            f'{tmp}/unit.log',
            '--control',
            f'unix:{tmp}/control.unit.sock',
            '--tmpdir',
            tmp,
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        env=env,
        check=True,
    )

    pid_file = Path(f'{tmp}/unit.pid')
    wait_for(lambda: pid_file.exists() and read(pid_file).strip(), 'pid file')
    pid = int(read(pid_file))

    yield tmp, pid

    os.kill(pid, signal.SIGTERM)
    wait_for(lambda: not alive(pid), 'daemon exit')

    shutil.rmtree(tmp, ignore_errors=True)


def test_app_stderr_rotation(daemon):
    tmp, pid = daemon

    path = f'{option.test_dir}/python/log_body'

    def app(**kwargs):
        return {
            "type": "python",
            "processes": 1,
            "path": path,
            "working_directory": path,
            "module": "wsgi",
            **kwargs,
        }

    # The worker opens the file as the user of the application.
    Path(f'{tmp}/app.log').touch()
    Path(f'{tmp}/app.log').chmod(0o666)

    def put():
        return client.put(
            url='/config',
            sock_type='unix',
            addr=f'{tmp}/control.unit.sock',
            body=json.dumps(
                {
                    "listeners": {
                        f"unix:{tmp}/own.sock": {"pass": "applications/own"},
                        f"unix:{tmp}/main.sock": {"pass": "applications/main"},
                        f"unix:{tmp}/lost.sock": {"pass": "applications/lost"},
                    },
                    "applications": {
                        "own": app(stderr=f'{tmp}/app.log'),
                        "main": app(),
                        # It cannot be opened, so the main log stays in use.
                        "lost": app(stderr=f'{tmp}/none/app.log'),
                    },
                }
            ),
        )['body']

    wait_for(Path(f'{tmp}/control.unit.sock').exists, 'control socket')
    assert 'success' in put()

    def post(name, body):
        resp = client.post(
            sock_type='unix', addr=f'{tmp}/{name}.sock', body=body
        )
        assert resp['status'] == 200

    post('own', 'own_before\n')
    post('main', 'main_before\n')
    post('lost', 'lost_before\n')

    Path(f'{tmp}/unit.log').rename(f'{tmp}/unit.log.1')
    os.kill(pid, signal.SIGUSR1)
    wait_for(Path(f'{tmp}/unit.log').exists, 'reopen')

    # A worker gets the new log by a message: poll for it.
    def moved(name):
        post(name, f'{name}_after\n')
        return f'{name}_after' in read(f'{tmp}/unit.log')

    wait_for(lambda: moved('main'), 'the new log of the "main" application')
    wait_for(lambda: moved('lost'), 'the new log of the "lost" application')

    post('own', 'own_after\n')

    assert 'own_before' in read(f'{tmp}/app.log')
    assert 'own_after' in read(f'{tmp}/app.log'), 'own file is kept'
    assert 'own_after' not in read(f'{tmp}/unit.log'), 'not in the main log'

    # A process that starts after the rotation keeps the file too.
    resp = client.get(url='/control/applications/own/restart', sock_type='unix',
                      addr=f'{tmp}/control.unit.sock')
    assert resp['status'] == 200
    time.sleep(1)
    post('own', 'own_late\n')
    assert 'own_late' in read(f'{tmp}/app.log'), 'late: own file is kept'
    assert 'own_late' not in read(f'{tmp}/unit.log'), 'late: not in main'
