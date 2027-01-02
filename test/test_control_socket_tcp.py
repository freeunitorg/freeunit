"""The control API on a TCP address: "--control 127.0.0.1:PORT".

Each test starts a unitd of its own.
"""

import json
import os
import pwd
import signal
import socket
from pathlib import Path

import pytest

from unit.http import HTTP1
from unit.unitd import Unitd

client = HTTP1()


@pytest.fixture
def port():
    with socket.socket() as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


@pytest.fixture
def unitd():
    instance = Unitd()
    # unitd makes certs/ and scripts/ in it, but not the directory.
    Path(instance.state).mkdir()

    yield instance

    instance.stop()


def start(unitd, port):
    unitd.start(control=f'127.0.0.1:{port}')
    unitd.wait_for(lambda: get(port), 'no answer on the TCP address')


def get(port):
    """The response to GET /config, or None."""
    with socket.socket() as sock:
        if sock.connect_ex(('127.0.0.1', port)) != 0:
            return None

    resp = client.get(url='/config', port=port, read_timeout=5)

    return resp if resp.get('status') == 200 else None


def controller(unitd):
    main = unitd.process.pid
    pids = Path(f'/proc/{main}/task/{main}/children').read_text().split()

    for pid in pids:
        try:
            cmdline = Path(f'/proc/{pid}/cmdline').read_bytes()
        except OSError:
            continue

        if b'controller' in cmdline:
            return int(pid)

    return None


def test_control_tcp(unitd, port):
    start(unitd, port)

    conf = unitd.returning(204)
    resp = client.put(url='/config', body=json.dumps(conf), port=port)

    assert resp['status'] == 200, 'PUT /config'
    assert unitd.get()['status'] == 204, 'applied'
    assert json.loads(get(port)['body']) == conf, 'GET /config'
    assert (
        json.loads(Path(f'{unitd.state}/conf.json').read_text()) == conf
    ), 'stored'
    assert not Path(unitd.control).exists(), 'no socket file'

    os.kill(unitd.process.pid, signal.SIGTERM)
    assert unitd.process.wait(timeout=30) == 0, 'clean exit'

    with socket.socket() as sock:
        assert sock.connect_ex(('127.0.0.1', port)) != 0, 'port closed'


def test_control_tcp_controller_restart(unitd, port):
    if not Path('/proc/self/task').is_dir():
        pytest.skip('needs /proc')

    start(unitd, port)

    conf = unitd.returning(204)
    resp = client.put(url='/config', body=json.dumps(conf), port=port)
    assert resp['status'] == 200, 'PUT /config'

    old = controller(unitd)
    assert old is not None, 'controller'

    os.kill(old, signal.SIGKILL)

    unitd.wait_for(
        lambda: controller(unitd) not in (None, old), 'no new controller'
    )

    resp = unitd.wait_for(lambda: get(port), 'no answer after the restart')
    assert json.loads(resp['body']) == conf, 'the stored configuration'


def test_control_tcp_in_use(unitd, port):
    start(unitd, port)

    second = Unitd()

    try:
        second.start(control=f'127.0.0.1:{port}')

        assert second.process.wait(timeout=30) == 1, 'exit status'
        assert 'Address already in use' in second.read_log(), 'the reason'

    finally:
        second.stop()

    assert get(port), 'the first one still answers'


def test_control_tcp_no_peer_check(unitd, port, require):
    # A TCP connection has no peer credentials, so every local user can
    # change the configuration: unitd(8) says so.  A Unix socket refuses the
    # same user, see test_control_socket_peer.py.  A new transport between
    # the control API and the core must not have this property by accident.
    require({'privileged_user': True})

    start(unitd, port)

    user = pwd.getpwnam('nobody')
    pid = os.fork()

    if pid == 0:
        code = 1

        try:
            os.setgroups([])
            os.setgid(user.pw_gid)
            os.setuid(user.pw_uid)

            resp = client.put(url='/config/settings', body='{}', port=port)
            code = 0 if resp['status'] == 200 else 2

        finally:
            os._exit(code)

    assert os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) == 0, 'PUT'
