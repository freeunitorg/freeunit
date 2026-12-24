"""The read-only status socket ("--status").

The second socket of the controller serves "GET /status", its subpaths and
"GET /metrics" only.  It exists so that a process which must not change the
configuration, such as a monitoring agent, can still read /status.  Every
other method is refused with 405 and every other path with 404, and the
control socket keeps working as before.

What it has in common with the control socket is in
test_control_status_sockets.py.
"""

import json
import os
import re
import resource
import socket
import sys
import time
from pathlib import Path

import pytest

from unit.unitd import has_ipv6, TIMEOUT, free_port, nobody, raw, req, unitd

# NXT_CONTROLLER_STATUS_CONNS and NXT_CONTROLLER_STATUS_TIMEOUT (seconds).
STATUS_CONNS = 16
STATUS_TIMEOUT = 5


def test_status_socket_get_status(unitd):
    unit = unitd(status=True)

    resp = req('get', '/status', unit.status)
    assert resp['status'] == 200, 'GET /status'

    body = json.loads(resp['body'])
    assert 'connections' in body, 'status body'
    assert 'requests' in body, 'status body requests'

    resp = req('get', '/status/connections', unit.status)
    assert resp['status'] == 200, 'GET /status/connections'
    assert 'accepted' in json.loads(resp['body']), 'connections body'

    resp = req('get', '/status/', unit.status)
    assert resp['status'] == 200, 'GET /status/'

    # The path is normalized before the check.
    resp = req('get', '/config/../status', unit.status)
    assert resp['status'] == 200, 'GET /config/../status'

    resp = req('get', '/status/nonexistent', unit.status)
    assert resp['status'] == 404, 'GET /status/nonexistent'


def test_status_socket_refuses_the_rest(unitd):
    unit = unitd(status=True)

    conf = '{"listeners":{},"routes":[],"applications":{}}'

    for method, url, body, code in [
        ('put', '/config', conf, 405),
        ('post', '/config/routes', '{}', 405),
        ('delete', '/config', b'', 405),
        ('delete', '/status', b'', 405),
        ('put', '/status', '{}', 405),
        ('get', '/config', b'', 404),
        ('get', '/', b'', 404),
        ('get', '/certificates', b'', 404),
        ('get', '/js_modules', b'', 404),
        ('get', '/control/applications/x/restart', b'', 404),
        ('get', '/statusx', b'', 404),
        ('put', '/metrics', '{}', 405),
        ('get', '/metrics/x', b'', 404),
        ('get', '/metricsx', b'', 404),
        ('get', '/status/../config', b'', 404),
        ('get', '/%63onfig', b'', 404),
    ]:
        resp = req(method, url, unit.status, body=body)
        assert resp['status'] == code, f'{method.upper()} {url}'

    # The configuration did not change.

    resp = req('get', '/config', unit.control)
    assert resp['status'] == 200, 'control GET /config'
    assert json.loads(resp['body']) == {
        'listeners': {},
        'routes': [],
        'applications': {},
    }, 'config unchanged'


def test_status_socket_no_body_read(unitd):
    """A PUT with a huge Content-Length is refused at once: the status
    socket never reads a request body."""
    unit = unitd(status=True)

    data = raw(
        unit.status,
        b'PUT /config HTTP/1.1\r\nHost: localhost\r\n'
        b'Content-Length: 1000000000\r\n\r\n{',
    )

    assert data.startswith(b'HTTP/1.1 405 '), 'refused without the body'


def test_status_socket_control_unchanged(unitd):
    unit = unitd(status=True)

    conf = {
        'listeners': {},
        'routes': [{'action': {'return': 204}}],
        'applications': {},
    }

    resp = req('put', '/config', unit.control, body=json.dumps(conf))
    assert resp['status'] == 200, 'control PUT /config'

    resp = req('get', '/config', unit.control)
    assert json.loads(resp['body']) == conf, 'control GET /config'

    resp = req('get', '/status', unit.control)
    assert resp['status'] == 200, 'control GET /status'

    resp = req('get', '/', unit.control)
    assert resp['status'] == 200, 'control GET /'

    resp = req('delete', '/config/routes', unit.control)
    assert resp['status'] == 200, 'control DELETE'


def test_status_socket_absent_by_default(unitd):
    unit = unitd()

    resp = req('get', '/status', unit.control)
    assert resp['status'] == 200, 'control GET /status'

    assert not list(Path(unit.dir).glob('status*')), 'no status files'


@pytest.mark.parametrize(
    'args',
    [('--status-mode', '0666'), ('--status-user', 'nobody')],
    ids=['mode', 'user'],
)
def test_status_socket_other_user(unitd, args):
    """A peer with another uid may read /status through the status
    socket when the mode or the owner of the socket file lets it.  The
    control socket still rejects it, even when its file mode would let it
    connect: the owner of the status socket is no peer of the control
    socket."""
    if os.geteuid() != 0:
        pytest.skip('requires root')

    user = nobody()
    peer = (user.pw_uid, user.pw_gid, [])

    unit = unitd(*args, status=True)

    os.chmod(unit.control, 0o666)

    get = b'GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n'

    resp = raw(unit.status, get, peer)
    assert resp.startswith(b'HTTP/1.1 200 '), 'nobody reads status'

    put = (
        b'PUT /config/routes HTTP/1.1\r\nHost: localhost\r\n'
        b'Content-Length: 2\r\n\r\n[]'
    )

    resp = raw(unit.status, put, peer)
    assert resp.startswith(b'HTTP/1.1 405 '), 'nobody cannot PUT'

    resp = raw(unit.control, get, peer)
    assert resp == b'', 'control socket rejects nobody'


def test_status_socket_other_user_default(unitd):
    """The status socket checks no peer credentials, so the default mode is
    what keeps the other users out."""
    if os.geteuid() != 0:
        pytest.skip('requires root')

    user = nobody()
    unit = unitd(status=True)

    resp = raw(
        unit.status,
        b'GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n',
        (user.pw_uid, user.pw_gid, []),
    )
    assert resp.startswith(b'connect: '), 'nobody cannot connect'
    assert b'Permission denied' in resp, 'reason'


def test_status_socket_same_as_control(unitd):
    """The status socket may not take over the control socket."""
    unit = unitd('--status', 'unix:{dir}/control.unit.sock', wait=False)

    assert unit.process.wait(timeout=TIMEOUT) != 0, 'unitd refused to start'

    # Neither the socket nor the temporary name it was bound to is left.
    assert not list(Path(unit.dir).glob('*.sock*')), 'no socket file'


def test_status_socket_abstract(unitd):
    """An abstract socket has no file permissions, and the status socket
    checks no peer credentials, so any process in the network namespace
    could read /status through one.  unitd refuses it before it makes any
    socket."""
    if not sys.platform.startswith('linux'):
        pytest.skip('abstract sockets are Linux only')

    name = f'unit-test-status-{os.getpid()}'

    unit = unitd('--status', f'unix:@{name}', wait=False)

    assert unit.process.wait(timeout=TIMEOUT) == 1, 'exit status'

    alerts = unit.alerts()

    assert len(alerts) == 1, 'one alert'
    assert 'cannot be an abstract UNIX socket' in alerts[0], 'reason'

    assert not Path(unit.control).exists(), 'no control socket file'

    # The name was never bound.
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        with pytest.raises(ConnectionRefusedError):
            sock.connect(f'\0{name}')


def closed_by_peer(sock):
    # Non-blocking: a socket with a timeout would first wait for data.
    sock.setblocking(False)

    try:
        return sock.recv(1, socket.MSG_PEEK) == b''

    except BlockingIOError:
        return False

    except ConnectionResetError:
        return True


def test_status_socket_connection_limit(unitd):
    """A peer of the status socket cannot hold connections until the
    controller runs out of descriptors and root is locked out of the
    control socket.  unitd runs with 128 descriptors, and the peer opens
    200 status connections, each with one byte of a request, so that none
    of them is idle and reclaimed."""

    # The soft and the hard limit: unitd raises its soft limit to the hard
    # one.
    def nofile():
        resource.setrlimit(resource.RLIMIT_NOFILE, (128, 128))

    unit = unitd(status=True, preexec_fn=nofile)

    held = []

    try:
        for _ in range(200):
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            held.append(sock)

            sock.settimeout(5)
            sock.connect(unit.status)

            try:
                sock.sendall(b'G')

            except (BrokenPipeError, ConnectionResetError):
                # Closed over the limit before the byte got there.
                pass

        resp = raw(
            unit.control, b'GET /config HTTP/1.1\r\nHost: localhost\r\n\r\n'
        )
        assert resp.startswith(b'HTTP/1.1 200 '), 'control socket answers'

        # The status socket closed all but STATUS_CONNS of them.

        deadline = time.monotonic() + 3

        while True:
            still_open = [s for s in held if not closed_by_peer(s)]

            if len(still_open) <= STATUS_CONNS:
                break

            assert time.monotonic() < deadline, (
                f'{len(still_open)} status connections open'
            )
            time.sleep(0.1)

        assert len(still_open) == STATUS_CONNS, 'connections held'

        assert (
            f'the status socket serves at most {STATUS_CONNS} connections'
            in unit.read_log()
        ), 'limit logged'

        # The ones it serves are closed when they do not send a request.

        deadline = time.monotonic() + STATUS_TIMEOUT * 3

        while not all(closed_by_peer(s) for s in still_open):
            assert time.monotonic() < deadline, 'held connections closed'
            time.sleep(0.2)

    finally:
        for sock in held:
            sock.close()

    resp = raw(
        unit.status, b'GET /status HTTP/1.1\r\nHost: localhost\r\n\r\n'
    )
    assert resp.startswith(b'HTTP/1.1 200 '), 'status socket serves again'


def test_status_socket_timeout(unitd):
    """A status connection that does not send its whole request is closed
    after STATUS_TIMEOUT.  A control connection keeps the 300 seconds it
    always had."""
    unit = unitd(status=True)

    partial = b'GET /status HTTP/1.1\r\nHost: localhost\r\n'

    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as status, \
            socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as control:

        status.settimeout(STATUS_TIMEOUT * 6)
        status.connect(unit.status)
        control.connect(unit.control)

        start = time.monotonic()

        status.sendall(partial)
        control.sendall(partial)

        assert status.recv(4096) == b'', 'status connection closed'

        elapsed = time.monotonic() - start

        assert (
            STATUS_TIMEOUT - 1 < elapsed < STATUS_TIMEOUT * 3
        ), f'closed after {elapsed:.1f} s'

        assert not closed_by_peer(control), 'control connection still open'


def parse_metrics(text):
    """A strict reading of the text format 0.0.4 as unitd writes it."""
    assert text.endswith('\n'), 'final line feed'
    assert '\r' not in text, 'no carriage return'

    samples = {}
    types = {}
    current = None

    for line in text[:-1].split('\n'):
        if line.startswith('# HELP '):
            current = line.split(' ')[2]
            assert current not in types, 'one group per metric'
            continue

        if line.startswith('# TYPE '):
            _, _, name, kind = line.split(' ')
            assert name == current, 'TYPE after HELP'
            assert kind in ('counter', 'gauge'), 'type'
            assert (kind == 'counter') == name.endswith('_total'), 'suffix'
            types[name] = kind
            continue

        match = re.fullmatch(
            r'(\w+)(\{(?:\w+="(?:[^"\\]|\\["\\n])*",?)+\})? (\d+)', line
        )
        assert match, f'sample {line!r}'
        assert match[1] == current, 'sample in its group'

        key = match[1] + (match[2] or '')
        assert key not in samples, 'one sample per series'
        samples[key] = int(match[3])

    return samples


def test_status_socket_metrics(unitd):
    unit = unitd(status=True)

    port = free_port()
    name = 'a"b\\c\nd \u0436'
    conf = {
        'listeners': {f'127.0.0.1:{port}': {'pass': 'routes'}},
        'routes': [{'action': {'return': 204}}],
        'applications': {
            app: {
                'type': 'external',
                'executable': '/bin/true',
                'processes': {'max': 1, 'spare': 0},
            }
            for app in ('plain', name)
        },
        'access_log': f'{unit.dir}/access.log',
    }

    resp = req('put', '/config', unit.control, body=json.dumps(conf))
    assert resp['status'] == 200, resp['body']

    for _ in range(3):
        resp = req('get', '/', ('127.0.0.1', port))
        assert resp['status'] == 204, 'request'

    for addr in (unit.status, unit.control):
        for url in ('/metrics', '/metrics/'):
            resp = req('get', url, addr)
            assert resp['status'] == 200, url
            assert (
                resp['headers']['Content-Type']
                == 'text/plain; version=0.0.4; charset=utf-8'
            ), 'content type'

        samples = parse_metrics(resp['body'])

        assert samples['unit_requests_total'] == 3, 'requests'
        assert samples['unit_connections_accepted_total'] == 3, 'accepted'
        assert samples['unit_access_log_lost_records_total'] == 0, 'lost'
        assert not [k for k in samples if 'telemetry' in k], 'no telemetry'

        for label in ('plain', 'a\\"b\\\\c\\nd \u0436'):
            key = f'unit_application_processes_running{{application="{label}"}}'
            assert samples[key] == 0, key

        assert [k for k in samples if k.startswith('unit_build_info{')]
        assert unit.dir not in resp['body'], 'no file names'

    resp = req('delete', '/config/access_log', unit.control)
    assert resp['status'] == 200, 'delete access_log'

    resp = req('get', '/metrics', unit.status)
    assert 'access_log' not in resp['body'], 'no access log'


def test_status_socket_no_file_names(unitd):
    unit = unitd(status=True)

    path = f'{unit.dir}/access.log'

    resp = req(
        'put', '/config/access_log', unit.control, body=json.dumps(path)
    )
    assert resp['status'] == 200, resp['body']

    full = json.loads(req('get', '/status', unit.control)['body'])
    public = json.loads(req('get', '/status', unit.status)['body'])

    assert full['access_log'] == {'lost': 0, 'path': path}, 'control'
    assert public['access_log'] == {'lost': 0}, 'status'

    resp = req('get', '/status/access_log/path', unit.status)
    assert resp['status'] == 404, 'no path'

    # Everything else is the same.

    del full['access_log']['path']

    for module in full['modules'].values():
        for item in module if isinstance(module, list) else [module]:
            del item['lib']

    assert public == full, 'the rest of the status'


@pytest.mark.parametrize(
    'address, host, warned',
    [
        ('127.0.0.1', '127.0.0.1', False),
        ('*', '127.0.0.1', True),
        ('[::1]', '::1', False),
        ('[::]', '::1', True),
    ],
)
def test_status_socket_tcp_warning(unitd, address, host, warned):
    if ':' in host and not has_ipv6():
        pytest.skip('requires IPv6')

    port = free_port()
    unit = unitd('--status', f'{address}:{port}')
    unit.wait((host, port))

    assert raw(
        (host, port),
        b'GET /status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
    ).startswith(b'HTTP/1.1 200 '), 'GET /status over TCP'

    assert (
        'has no access control and no TLS' in unit.read_log()
    ) == warned, 'warning'


def test_status_socket_large_report(unitd):
    """A report of more than 16 KB comes to the controller in parts."""
    unit = unitd(status=True)

    # The names are the end of the report.
    names = [f'{i:03}' + 'x' * 200 for i in range(120)]
    conf = {
        'listeners': {},
        'applications': {
            name: {
                'type': 'external',
                'executable': '/bin/true',
                'processes': {'max': 1, 'spare': 0},
            }
            for name in names
        },
    }

    resp = req('put', '/config', unit.control, json.dumps(conf))
    assert resp['status'] == 200, 'configuration'

    for addr in (unit.control, unit.status):
        resp = req('get', '/status', addr)
        assert resp['status'] == 200, 'GET /status'
        assert sorted(json.loads(resp['body'])['applications']) == names

    resp = req('get', '/metrics', unit.status)
    assert resp['status'] == 200, 'GET /metrics'
    assert (
        sorted(
            re.findall(
                r'^unit_application_requests_active{application="(.*)"} 0$',
                resp['body'],
                re.M,
            )
        )
        == names
    ), 'names in the metrics'
