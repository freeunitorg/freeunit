"""The read-only status socket ("--status").

It lets a process that must not change the configuration, such as a web
application worker, read /status.
"""

import json
import os
import resource
import select
import socket
import stat
import time
from pathlib import Path

import pytest

from test_control_socket_peer import _get, _peer_ids
from test_controller_router_death import gate, slow_application
from test_python_control_socket_fd import (
    listen_inode,
    socket_inodes,
    title_of,
)
from unit import port as port_map
from unit.http import HTTP1
from unit.option import option
from unit.unitd import Unitd
from unit.utils import waitforfiles, waitforsocket

client = HTTP1()

# NXT_CONTROLLER_STATUS_CONNS and NXT_CONTROLLER_STATUS_TIMEOUT (seconds).
STATUS_CONNS = 16
STATUS_TIMEOUT = 5


@pytest.fixture
def unitd():
    instance = Unitd()
    instance.status = f'{instance.dir}/status.unit.sock'
    # unitd makes certs/ and scripts/ in it, but not the directory.
    Path(instance.state).mkdir()

    yield instance

    gate(instance).unlink(missing_ok=True)
    instance.stop()


def start(unitd, *args, **kwargs):
    unitd.start('--status', f'unix:{unitd.status}', *args, **kwargs)

    assert waitforfiles(unitd.status, unitd.control), 'unitd did not start'


def http(method, addr, url='/config', **kwargs):
    return client.http(method, url=url, sock_type='unix', addr=addr, **kwargs)


def test_status_socket_get(unitd):
    start(unitd)

    # The path is normalized before the check.
    for url in ('/status', '/status/', '/config/../status'):
        resp = unitd.get(url, unitd.status)
        assert resp['status'] == 200, url
        assert 'connections' in json.loads(resp['body']), url

    assert unitd.get('/status/connections', unitd.status)['status'] == 200
    assert unitd.get('/status/nonexistent', unitd.status)['status'] == 404


def test_status_socket_refuses_the_rest(unitd):
    start(unitd)

    conf = unitd.applied()

    for method, url in (
        ('PUT', '/config'),
        ('POST', '/config/routes'),
        ('DELETE', '/config'),
        ('PUT', '/status'),
        ('DELETE', '/status'),
    ):
        resp = http(method, unitd.status, url, body='{}')
        assert resp['status'] == 405, f'{method} {url}'

    for url in (
        '/',
        '/config',
        '/certificates',
        '/js_modules',
        '/control/applications/x/restart',
        '/statusx',
        '/status/../config',
        '/%63onfig',
    ):
        assert unitd.get(url, unitd.status)['status'] == 404, url

    assert unitd.applied() == conf, 'the configuration did not change'


def test_status_socket_no_body_read(unitd):
    """The controller does not wait for the body of a request that it
    refuses, nor allocate a buffer for it."""
    start(unitd)

    headers = {'Host': 'localhost', 'Content-Length': '1000000000'}
    resp = http('PUT', unitd.status, headers=headers, body='{')
    assert resp['status'] == 405, 'refused without the body'


def test_status_socket_control_unchanged(unitd):
    start(unitd)

    conf = unitd.returning(204)
    resp = http('PUT', unitd.control, body=json.dumps(conf))
    assert resp['status'] == 200, 'PUT /config'
    assert unitd.applied() == conf, 'GET /config'

    for url in ('/', '/status'):
        assert unitd.get(url, unitd.control)['status'] == 200, url


@pytest.mark.parametrize(
    'args, status, control',
    [
        ((), 0o600, 0o600),
        (('--status-mode', '0660'), 0o660, 0o600),
        (('--control-mode', '0660'), 0o600, 0o660),
    ],
)
def test_status_socket_mode(unitd, args, status, control):
    start(unitd, *args)

    assert stat.S_IMODE(os.stat(unitd.status).st_mode) == status, 'status'
    assert stat.S_IMODE(os.stat(unitd.control).st_mode) == control, 'control'


def test_status_socket_owner(unitd, require):
    require({'privileged_user': True})

    user, group = _peer_ids()
    start(
        unitd, '--status-user', user.pw_name, '--status-group', group.gr_name
    )

    st = os.stat(unitd.status)
    assert (st.st_uid, st.st_gid) == (user.pw_uid, group.gr_gid), 'status'

    st = os.stat(unitd.control)
    assert (st.st_uid, st.st_gid) == (0, 0), 'control'


def test_status_socket_other_user(unitd, require):
    """The file mode lets another user connect to both sockets, and only
    the control socket checks who that is."""
    require({'privileged_user': True})

    user, _ = _peer_ids()
    start(unitd, '--status-mode', '0666', '--control-mode', '0666')

    def get(addr):
        return _get(
            addr, uid=user.pw_uid, gid=user.pw_gid, groups=[], url='/status'
        )

    assert get(unitd.status).startswith('HTTP/1.1 200'), 'status'
    assert get(unitd.control) == '', 'control'


def test_status_socket_tcp(unitd):
    port = port_map.port(8081)
    unitd.start('--status', f'127.0.0.1:{port}')
    waitforsocket(port)

    assert client.get(url='/status', port=port)['status'] == 200, '/status'
    assert client.get(url='/config', port=port)['status'] == 404, '/config'


def test_status_socket_same_as_control(unitd):
    unitd.start('--status', f'unix:{unitd.control}')

    assert unitd.process.wait(timeout=10) == 1, 'exit status'
    assert 'socket already in use' in unitd.read_log(), 'reason'


def test_status_socket_abstract(unitd, require):
    """The file permissions are all that guards the status socket, and an
    abstract one has none."""
    require({'features': {'unix_abstract': True}})

    address = f'unix:@{unitd.dir}'
    unitd.start('--status', address)

    assert unitd.process.wait(timeout=10) == 1, 'exit status'

    (alert,) = unitd.alerts()
    assert f'"{address}" cannot be an abstract UNIX socket' in alert, 'reason'
    assert not Path(unitd.control).exists(), 'no control socket file'


def test_status_socket_control_none(unitd):
    """Without the control API the status socket still answers."""
    unitd.start('--status', f'unix:{unitd.status}', control='none')
    assert waitforfiles(unitd.status), 'no status socket'

    assert unitd.get('/status', unitd.status)['status'] == 200, '/status'
    assert not Path(unitd.control).exists(), 'no control socket'

    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts() == [], 'no alerts'
    assert not Path(unitd.status).exists(), 'status socket removed'


@pytest.mark.skipif(option.system != 'Linux', reason='/proc is Linux only')
def test_status_socket_fd(unitd):
    """main makes the socket before it forks, and only the controller may
    keep it: an application that had it could accept its connections."""
    start(unitd)

    # The controller answers when the router has started.
    assert unitd.get('/status', unitd.status)['status'] == 200, '/status'

    inode = listen_inode(unitd.process.pid, unitd.status)
    assert inode is not None, 'status listen socket in /proc/net/unix'

    # A title is "unit: router".
    assert {
        title_of(pid).split()[1]: inode in socket_inodes(pid)
        for pid in unitd.left()
    } == {'main': True, 'controller': True, 'router': False}


def test_status_socket_connection_limit(unitd):
    """The peers of the status socket cannot use up the descriptors of the
    controller, and root still gets to the control socket."""
    start(
        unitd,
        preexec_fn=lambda: resource.setrlimit(
            resource.RLIMIT_NOFILE, (128, 128)
        ),
    )

    held = []

    for _ in range(200):
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(5)
        sock.connect(unitd.status)
        held.append(sock)

        try:
            # An idle connection would be closed when descriptors run out.
            sock.sendall(b'G')
        except (BrokenPipeError, ConnectionResetError):
            pass

    # In time: STATUS_TIMEOUT would free the descriptors only later.
    resp = http('GET', unitd.control, read_timeout=STATUS_TIMEOUT - 1)
    assert resp.get('status') == 200, 'control'

    # A closed connection is readable, and one that is served is not yet.
    unitd.wait_for(
        lambda: len(select.select(held, [], [], 0)[0])
        == len(held) - STATUS_CONNS,
        f'not {STATUS_CONNS} connections are served',
    )
    assert f'serves at most {STATUS_CONNS} connections' in unitd.read_log()

    for sock in held:
        sock.close()

    # By this answer the controller has seen the connections closed.
    assert unitd.get('/config', unitd.control)['status'] == 200, 'control'
    assert unitd.get('/status', unitd.status)['status'] == 200, 'status again'


def test_status_socket_timeout(unitd):
    """A status connection has STATUS_TIMEOUT to send its request, and a
    control connection keeps its 300 seconds."""
    start(unitd)

    status, control = (
        http(b'GET /status HTTP/1.1\r\n', addr, raw=True, no_recv=True)
        for addr in (unitd.status, unitd.control)
    )
    begin = time.monotonic()

    ready = select.select([status, control], [], [], STATUS_TIMEOUT * 3)[0]
    elapsed = time.monotonic() - begin

    assert ready == [status], 'only the status connection is closed'
    assert status.recv(1) == b'', 'closed without an answer'
    assert elapsed > STATUS_TIMEOUT - 1, f'closed after {elapsed:.1f} s'

    status.close()
    control.close()


def test_status_socket_waits_for_reconfiguration(unitd, require):
    """STATUS_TIMEOUT is not for the wait for an answer.  A request that
    waits longer than that behind a reconfiguration is still answered."""
    require({'modules': {'python': 'any'}})

    start(unitd)

    conf = json.dumps(slow_application(unitd))
    put = http('PUT', unitd.control, body=conf, no_recv=True)

    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.connect(unitd.status)

        # The controller finds nothing to read, and starts the read timer.
        time.sleep(0.5)

        client.get(url='/status', sock=sock, no_recv=True)

        ready = select.select([sock], [], [], STATUS_TIMEOUT)[0]
        assert ready == [], 'neither closed nor answered yet'

        gate(unitd).unlink()

        assert client.recvall(sock).startswith(b'HTTP/1.1 200 '), 'status'

    assert client.recvall(put).startswith(b'HTTP/1.1 200 '), 'PUT /config'
    put.close()
