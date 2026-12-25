"""The receiver of a message with a descriptor has no free one.  The control
API must answer with an error, and work after the shortage."""

import contextlib
import json
import os
import resource
import signal
import subprocess
import time
from pathlib import Path

import pytest

from unit.control import Control
from unit.http import HTTP1
from unit.option import option
from unit.unitd import Unitd
from unit.utils import waitforfiles

if option.system != 'Linux':
    pytest.skip('requires prlimit()', allow_module_level=True)

client = Control()
http = HTTP1()


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def put(unitd, *addrs, **kwargs):
    conf = {
        "listeners": {addr: {"pass": "routes"} for addr in addrs},
        "routes": [{"action": {"return": 204}}],
    }

    return client.put(
        url='/config',
        sock_type='unix',
        addr=unitd.control,
        body=json.dumps(conf),
        **kwargs,
    )


def start(unitd):
    Path(unitd.state).mkdir()

    # prlimit() needs a router that runs as the user of the test.
    args = ()

    if os.geteuid() == 0:
        args = ('--user', 'root', '--group', 'root')

    unitd.start(*args)
    assert waitforfiles(unitd.control), unitd.read_log()
    assert 'success' in put(unitd, f'unix:{unitd.listener}')['body']

    out = subprocess.check_output(
        ['ps', '-o', 'pid=,args=', '--ppid', str(unitd.process.pid)], text=True
    )

    return next(
        int(line.split()[0]) for line in out.splitlines() if 'router' in line
    )


class NoFreeDescriptor:
    """Leaves a process only the given number of free descriptors."""

    def __init__(self, pid, spare=0):
        self.pid = pid
        self.spare = spare
        self.limits = resource.prlimit(pid, resource.RLIMIT_NOFILE)

    def __enter__(self):
        used = {int(fd) for fd in os.listdir(f'/proc/{self.pid}/fd')}
        free = [
            fd for fd in range(len(used) + self.spare + 1) if fd not in used
        ]

        resource.prlimit(
            self.pid,
            resource.RLIMIT_NOFILE,
            (free[self.spare], self.limits[1]),
        )

    def __exit__(self, *args):
        resource.prlimit(self.pid, resource.RLIMIT_NOFILE, self.limits)


def check_after(unitd):
    """The next configuration is applied, with the same new listener."""

    addr = f'{unitd.dir}/new.sock'

    body = put(unitd, f'unix:{unitd.listener}', f'unix:{addr}')['body']

    assert 'success' in body, unitd.read_log()
    assert unitd.get()['status'] == 204
    assert unitd.get(addr=addr)['status'] == 204


def test_port_truncated_conf(unitd):
    """The descriptor of the configuration, from the controller."""

    router = start(unitd)

    with NoFreeDescriptor(router):
        resp = put(unitd, f'unix:{unitd.listener}', read_timeout=5)

    assert resp['status'] == 500, 'refused'
    assert 'control data truncated on message' in unitd.read_log()

    check_after(unitd)


def test_port_truncated_listener(unitd):
    """The descriptor of a new listener, from main."""

    router = start(unitd)
    main = unitd.process.pid
    new = Path(f'{unitd.dir}/new.sock')

    # The configuration reaches the router, and main does not answer it yet.
    os.kill(main, signal.SIGSTOP)

    try:
        sock = put(
            unitd, f'unix:{unitd.listener}', f'unix:{new}', no_recv=True
        )

        # Nothing shows when the request of the router waits for main.
        time.sleep(1)

        with NoFreeDescriptor(router):
            os.kill(main, signal.SIGCONT)

            sock.settimeout(5)
            answer = sock.recv(4096)
            sock.close()

    finally:
        os.kill(main, signal.SIGCONT)

    assert b' 500 ' in answer, 'refused'
    assert 'truncated on message type 0 ' in unitd.read_log(), 'a reply'

    unitd.wait_for(lambda: not new.exists(), 'the socket file is removed')

    check_after(unitd)


def test_port_truncated_conf_store(unitd):
    """The descriptor of the configuration to store, from the controller."""

    start(unitd)

    with NoFreeDescriptor(unitd.process.pid):
        # The same listener: main opens no socket, it only stores.
        resp = put(unitd, f'unix:{unitd.listener}', read_timeout=5)

    assert resp['status'] == 500, 'not stored'
    assert 'Failed to store the configuration' in resp['body']
    assert 'control data truncated on message' in unitd.read_log()

    check_after(unitd)


def put_app(unitd, processes, **kwargs):
    if 'python' not in option.available['modules']:
        pytest.skip('requires the Python module')

    path = f'{option.test_dir}/python/empty'

    conf = {
        "listeners": {f'unix:{unitd.listener}': {"pass": "applications/app"}},
        "applications": {
            "app": {
                "type": "python",
                "path": path,
                "working_directory": path,
                "module": "wsgi",
                "processes": processes,
            }
        },
    }

    return client.put(
        url='/config',
        sock_type='unix',
        addr=unitd.control,
        body=json.dumps(conf),
        **kwargs,
    )


def children(pid):
    out = subprocess.run(
        ['ps', '-o', 'pid=', '--ppid', str(pid)],
        capture_output=True,
        text=True,
        check=False,
    )

    # ps exits with 1 both for no match and for an error, which it explains.
    assert out.returncode == 0 or not out.stderr, out.stderr

    return out.stdout.split()


def app_processes(unitd):
    """The children of the prototypes.  Router and controller have none."""

    return [pid for p in children(unitd.process.pid) for pid in children(p)]


# The router takes a few descriptors before the port arrives, and how many
# depends on the build.  Some of these numbers leave none for the port.
SPARE = range(8)

REFUSED = 'the router could not take the port of process'


def test_port_truncated_new_port_conf(unitd):
    """The port of a process that a new configuration starts."""

    router = start(unitd)

    for spare in SPARE:
        with NoFreeDescriptor(router, spare):
            resp = put_app(unitd, {"spare": 1, "max": 1}, read_timeout=5)

        assert resp.get('status') in (200, 500), f'{spare} spare: answered'

        check_after(unitd)

    assert REFUSED in unitd.read_log()


def test_port_truncated_new_port_request(unitd):
    """The port of a process that a request starts."""

    router = start(unitd)

    for spare in SPARE:
        assert 'success' in put_app(unitd, {"spare": 0, "max": 1})['body']

        with NoFreeDescriptor(router, spare):
            for _ in range(4):
                # The router closes a connection that it cannot serve.
                with contextlib.suppress(OSError):
                    http.get(
                        sock_type='unix', addr=unitd.listener, read_timeout=1
                    )

                assert len(app_processes(unitd)) <= 1, f'{spare} spare: max'

        assert unitd.get()['status'] == 200, f'{spare} spare: after'

        check_after(unitd)

    assert REFUSED in unitd.read_log()
