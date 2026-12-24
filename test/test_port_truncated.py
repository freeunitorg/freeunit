"""The receiver of a message with a descriptor has no free one.  The control
API must answer with an error, and work after the shortage."""

import json
import os
import resource
import signal
import subprocess
import time
from pathlib import Path

import pytest

from unit.control import Control
from unit.option import option
from unit.unitd import Unitd
from unit.utils import waitforfiles

if option.system != 'Linux':
    pytest.skip('requires prlimit()', allow_module_level=True)

client = Control()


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
    """Sets the limit of a process to its lowest free descriptor."""

    def __init__(self, pid):
        self.pid = pid
        self.limits = resource.prlimit(pid, resource.RLIMIT_NOFILE)

    def __enter__(self):
        used = {int(fd) for fd in os.listdir(f'/proc/{self.pid}/fd')}
        free = next(fd for fd in range(len(used) + 1) if fd not in used)

        resource.prlimit(
            self.pid, resource.RLIMIT_NOFILE, (free, self.limits[1])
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
