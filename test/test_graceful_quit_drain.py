"""
SIGQUIT drains the router, not only the application workers (issue #968).

SIGQUIT is the graceful stop: an application worker finishes the request it
is serving before it exits.  The router has to stay up for that response to
reach the client.  It used to exit as soon as main forwarded the QUIT, so
the worker's reply failed with "sendmsg(...) failed: Broken pipe" and the
client got an empty reply.

On a graceful QUIT the router now stops accepting, closes its idle
keep-alive connections, answers in-flight requests with "Connection: close",
and exits when no client connection is left (or a drain timeout passes).
A request that waits for a process gets 503.  SIGTERM stays the fast exit.
"""

import json
import os
import signal
import socket
import subprocess
import sys
import time

import pytest
from packaging import version

from conftest import unit_instance
from unit import port as port_map
from unit.applications.lang.python import ApplicationPython
from unit.applications.websockets import ApplicationWebsocket
from unit.option import option
from unit.utils import public_dir

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

DELAY = 3
START = 1.5
TIMEOUT = 30


@pytest.fixture(autouse=True)
def _require_restart(request):
    if not request.config.getoption('--restart'):
        pytest.skip('signals the unitd master process; needs --restart')


def _connect():
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.settimeout(TIMEOUT)
    sock.connect(('127.0.0.1', port_map.port(8080)))
    return sock


def _send(sock, tag, delay=0, close=False):
    sock.sendall(
        (
            'GET / HTTP/1.1\r\n'
            'Host: localhost\r\n'
            f'X-Tag: {tag}\r\n'
            f'X-Delay: {delay}\r\n'
            + ('Connection: close\r\n' if close else '')
            + '\r\n'
        ).encode()
    )


def _recv_until_eof(sock, timeout=TIMEOUT):
    sock.settimeout(timeout)
    data = b''
    deadline = time.monotonic() + timeout

    while time.monotonic() < deadline:
        try:
            chunk = sock.recv(4096)
        except (ConnectionResetError, socket.timeout):
            break

        if not chunk:
            break

        data += chunk

    return data


def _recv_response(sock):
    """Read one Content-Length-delimited response on a keep-alive conn."""
    data = b''

    while b'\r\n\r\n' not in data:
        chunk = sock.recv(4096)
        assert chunk, f'connection closed before headers: {data!r}'
        data += chunk

    head, body = data.split(b'\r\n\r\n', 1)
    length = 0

    for line in head.split(b'\r\n')[1:]:
        name, value = line.split(b':', 1)
        if name.strip().lower() == b'content-length':
            length = int(value)

    while len(body) < length:
        chunk = sock.recv(4096)
        assert chunk, 'connection closed inside the body'
        body += chunk

    return head, body


def _load(processes=2):
    client.load('requeue_count', processes=processes)

    sock = _connect()
    _send(sock, 'warm', close=True)
    assert _recv_until_eof(sock).startswith(b'HTTP/1.1 200'), 'warm-up'
    sock.close()


def test_sigquit_delivers_inflight_response(unit_pid, skip_alert):
    _load()

    sock = _connect()
    _send(sock, 'inflight', delay=DELAY, close=True)

    time.sleep(1)

    os.kill(unit_pid, signal.SIGQUIT)

    resp = _recv_until_eof(sock)
    sock.close()

    assert resp.startswith(b'HTTP/1.1 200'), (
        f'SIGQUIT must let the in-flight request complete, got {resp!r}'
    )
    assert resp.endswith(b'\r\n\r\ninflight'), resp


def test_sigquit_closes_idle_and_stops_accepting(unit_pid, skip_alert):
    _load()

    idle = _connect()
    _send(idle, 'idle')
    head, body = _recv_response(idle)
    assert head.startswith(b'HTTP/1.1 200') and body == b'idle'

    busy = _connect()
    _send(busy, 'busy', delay=DELAY)

    time.sleep(1)

    start = time.monotonic()
    os.kill(unit_pid, signal.SIGQUIT)

    # The idle keep-alive connection is closed at once, not after the drain.
    assert _recv_until_eof(idle, timeout=DELAY) == b''
    assert time.monotonic() - start < DELAY - 1, 'idle conn closed late'
    idle.close()

    # A connection made after SIGQUIT is not served.
    try:
        late = _connect()
        _send(late, 'late', close=True)
        late_resp = _recv_until_eof(late)
        late.close()
    except OSError:
        late_resp = b''

    assert not late_resp.startswith(b'HTTP/1.1 200'), late_resp

    if sys.platform.startswith('linux'):
        # The listening socket is shut down: new connections are refused.
        for _ in range(20):
            try:
                _connect().close()
            except ConnectionRefusedError:
                break
            time.sleep(0.05)
        else:
            assert False, 'connections are still accepted'

    # The in-flight keep-alive request completes, and the router asks the
    # client to close because it is going away.
    head, body = _recv_response(busy)
    assert head.startswith(b'HTTP/1.1 200'), head
    assert body == b'busy'
    assert b'connection: close' in head.lower(), head
    assert _recv_until_eof(busy, timeout=5) == b''
    busy.close()


def test_sigquit_answers_waiting_request(unit_pid, skip_alert):
    _load(processes=1)

    inflight = _connect()
    _send(inflight, 'inflight', delay=DELAY, close=True)

    time.sleep(1)

    waiting = _connect()
    _send(waiting, 'waiting', close=True)

    time.sleep(0.5)

    start = time.monotonic()
    os.kill(unit_pid, signal.SIGQUIT)

    resp = _recv_until_eof(inflight)
    inflight.close()
    assert resp.endswith(b'\r\n\r\ninflight'), resp

    # The only process exits after its request, and no process starts
    # during the drain: the waiting request is answered, not dropped.
    resp = _recv_until_eof(waiting)
    waiting.close()
    assert resp.startswith(b'HTTP/1.1 503'), resp
    assert time.monotonic() - start < DELAY + 2, 'answered late'


def _slow_start_app(temp_dir, start, processes):
    """An application that takes "start" seconds to import."""
    app_dir = f'{temp_dir}/slow_start'
    os.mkdir(app_dir)

    with open(f'{app_dir}/wsgi.py', 'w', encoding='utf-8') as f:
        f.write(
            'import time\n'
            f'time.sleep({start})\n'
            'def application(environ, start_response):\n'
            "    start_response('200', [('Content-Length', '7')])\n"
            "    return [b'started']\n"
        )

    return {
        'type': client.get_application_type(),
        'path': app_dir,
        'working_directory': app_dir,
        'module': 'wsgi',
        'processes': processes,
    }


def test_sigquit_while_process_starts(unit_pid, skip_alert, temp_dir):
    """
    SIGQUIT comes while the processes that waiting requests need are starting.

    The prototype and main write the QUIT to the bare socket of such a process.
    If the process read a message of the router first, it took the QUIT for
    the shared memory segment that the router sent next.  It then waited for
    the segment for ever, and unitd did not exit.  Four processes, because one
    of them often reads the QUIT first.
    """
    app = _slow_start_app(
        temp_dir, START, {'max': 4, 'spare': 0, 'idle_timeout': 20}
    )

    assert 'success' in client.conf(
        {
            'listeners': {'*:8080': {'pass': 'applications/slow_start'}},
            'applications': {'slow_start': app},
        }
    )

    socks = [_connect() for _ in range(4)]

    for sock in socks:
        _send(sock, 'waiting', close=True)

    time.sleep(START / 3)

    os.kill(unit_pid, signal.SIGQUIT)

    # A process serves its request, or reads the QUIT first and exits.
    for sock in socks:
        resp = _recv_until_eof(sock)
        sock.close()

        assert resp.startswith((b'HTTP/1.1 200', b'HTTP/1.1 503')), resp

    # Main exits after its last child.
    try:
        assert unit_instance['process'].wait(10) == 0, 'exit code'

    except subprocess.TimeoutExpired:
        pytest.fail('unitd still runs after a graceful quit')


def test_sigterm_cuts_drain_short(unit_pid, skip_alert):
    skip_alert(r'last message send failed')

    _load()

    sock = _connect()
    _send(sock, 'inflight', delay=DELAY + 2, close=True)

    time.sleep(1)

    os.kill(unit_pid, signal.SIGQUIT)
    time.sleep(0.5)

    start = time.monotonic()
    os.kill(unit_pid, signal.SIGTERM)

    resp = _recv_until_eof(sock)
    sock.close()

    assert not resp.startswith(b'HTTP/1.1 200'), resp
    assert time.monotonic() - start < DELAY, 'SIGTERM did not end the drain'


def test_sigquit_drain_timeout(unit_pid, skip_alert, wait_for_record):
    skip_alert(r'last message send failed')

    _load()

    # Longer than the router's drain bound (NXT_ROUTER_DRAIN_TIMEOUT, 8 s).
    sock = _connect()
    _send(sock, 'slow', delay=12, close=True)

    time.sleep(1)

    start = time.monotonic()
    os.kill(unit_pid, signal.SIGQUIT)

    resp = _recv_until_eof(sock)
    elapsed = time.monotonic() - start
    sock.close()

    assert resp == b'', resp
    assert 7 < elapsed < 11, f'drain ended after {elapsed:.1f} s'
    assert wait_for_record(r'still busy after 8000 ms') is not None


def _put_raw(path, body):
    # Send the request and do not wait: the answer may never come, because
    # the controller exits on the QUIT that follows.
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(f'{option.temp_dir}/control.unit.sock')
    body = port_map.remap_body(body)
    sock.sendall(
        (
            f'PUT {port_map.remap(path)} HTTP/1.1\r\n'
            'Host: localhost\r\n'
            f'Content-Length: {len(body)}\r\n'
            'Connection: close\r\n'
            '\r\n'
            f'{body}'
        ).encode()
    )
    return sock


def test_sigquit_listener_added_during_drain(unit_pid, skip_alert):
    # A configuration that is being applied when the graceful quit comes
    # adds its listener after the existing ones were shut down.  It must not
    # accept either: the drain lasts while a client connection is left, and
    # such a listener would serve new clients until then.
    _load()

    busy = _connect()
    _send(busy, 'busy', delay=DELAY, close=True)

    time.sleep(1)

    ctl = _put_raw(
        '/config/listeners/*:8081',
        '{"pass": "applications/requeue_count"}',
    )
    os.kill(unit_pid, signal.SIGQUIT)

    served = []

    for _ in range(40):
        try:
            sock = socket.create_connection(
                ('127.0.0.1', port_map.port(8081)), timeout=1
            )
        except OSError:
            time.sleep(0.05)
            continue

        try:
            _send(sock, 'late', close=True)
            late = _recv_until_eof(sock, timeout=1)
        except OSError:
            late = b''

        sock.close()

        if late.startswith(b'HTTP/1.1 200'):
            served.append(late)
            break

        time.sleep(0.05)

    ctl.close()

    assert not served, f'a listener added during the drain served: {served}'

    resp = _recv_until_eof(busy)
    busy.close()
    assert resp.startswith(b'HTTP/1.1 200'), resp


@pytest.mark.skipif(
    not sys.platform.startswith('linux'),
    reason='shutdown() of a listening socket refuses connections on Linux',
)
def test_sigquit_while_configuration_waits(
    unit_pid, skip_alert, temp_dir, search_in_file
):
    # A configuration that waits for an application to start holds the
    # listeners of the current one.  SIGQUIT must shut them down too: clients
    # connected to the port and got no answer until the drain ended.
    _load()

    busy = _connect()
    _send(busy, 'busy', delay=DELAY, close=True)

    ctl = _put_raw(
        '/config/applications/slow_start',
        json.dumps(_slow_start_app(temp_dir, DELAY + 1, 1)),
    )

    time.sleep(1)

    os.kill(unit_pid, signal.SIGQUIT)

    refused = time.monotonic() + 1

    while time.monotonic() < refused:
        try:
            _connect().close()
        except ConnectionRefusedError:
            break
        time.sleep(0.05)

    else:
        assert False, 'connections are still accepted'

    resp = _recv_until_eof(busy)
    busy.close()
    ctl.close()
    assert resp.startswith(b'HTTP/1.1 200'), resp

    # The start of the application was cancelled, it did not fail.
    assert search_in_file(r'produced no process') is None


def test_sigquit_open_websocket(unit_pid, skip_alert, temp_dir):
    # The drain does not end while a WebSocket is open, so it runs into its
    # limit.  The application must then hear that the connection is gone and
    # shut down: its graceful quit waited for the WebSocket, and unitd did
    # not exit.
    if any(
        version.parse(v) < version.parse('3.5')
        for v in option.available['modules']['python']
    ):
        pytest.skip('ASGI needs Python 3.5')

    skip_alert(r'last message send failed')

    app_dir = f'{temp_dir}/ws_quit'
    os.mkdir(app_dir)

    # The application writes its log here; as root it runs as nobody.
    public_dir(app_dir)

    with open(f'{app_dir}/asgi.py', 'w', encoding='utf-8') as f:
        f.write(
            'async def application(scope, receive, send):\n'
            '    while True:\n'
            "        kind = (await receive())['type']\n"
            f"        with open('{app_dir}/log', 'a') as f:\n"
            "            f.write(kind + '\\n')\n"
            "        if kind == 'lifespan.startup':\n"
            "            await send({'type': kind + '.complete'})\n"
            "        elif kind == 'lifespan.shutdown':\n"
            "            await send({'type': kind + '.complete'})\n"
            '            return\n'
            "        elif kind == 'websocket.connect':\n"
            "            await send({'type': 'websocket.accept'})\n"
            "        elif kind == 'websocket.disconnect':\n"
            '            return\n'
        )

    assert 'success' in client.conf(
        {
            'listeners': {'*:8080': {'pass': 'applications/ws_quit'}},
            'applications': {
                'ws_quit': {
                    'type': client.get_application_type(),
                    'path': app_dir,
                    'working_directory': app_dir,
                    'module': 'asgi',
                    'protocol': 'asgi',
                }
            },
        }
    )

    resp, sock, _ = ApplicationWebsocket().upgrade()
    assert resp['status'] == 101, 'upgrade'

    os.kill(unit_pid, signal.SIGQUIT)

    try:
        assert unit_instance['process'].wait(15) == 0, 'exit code'

    except subprocess.TimeoutExpired:
        pytest.fail('unitd still runs after a graceful quit')

    finally:
        sock.close()

    with open(f'{app_dir}/log', encoding='utf-8') as f:
        assert f.read().split() == [
            'lifespan.startup',
            'websocket.connect',
            'websocket.disconnect',
            'lifespan.shutdown',
        ]


def test_sigquit_websocket_second_thread(unit_pid, skip_alert, temp_dir):
    if any(
        version.parse(v) < version.parse('3.5')
        for v in option.available['modules']['python']
    ):
        pytest.skip('ASGI needs Python 3.5')

    # The drain does not end while a WebSocket is open, so it runs into its
    # limit.  The application must hear of it on the thread that serves the
    # WebSocket, also when the main thread has already quit.
    skip_alert(r'last message send failed')

    app_dir = f'{temp_dir}/ws_threads'
    os.mkdir(app_dir)
    public_dir(app_dir)

    with open(f'{app_dir}/asgi.py', 'w', encoding='utf-8') as f:
        f.write(
            'import threading, time\n'
            'def log(s):\n'
            f"    with open('{app_dir}/log', 'a') as f:\n"
            "        f.write(s + '\\n')\n"
            'async def application(scope, receive, send):\n'
            "    main = threading.current_thread() is threading.main_thread()\n"
            "    if scope['type'] == 'http':\n"
            '        if main:\n'
            "            log('main is busy')\n"
            '            time.sleep(3)\n'
            "        await send({'type': 'http.response.start', 'status': 200,"
            " 'headers': [(b'content-length', b'0')]})\n"
            "        await send({'type': 'http.response.body', 'body': b''})\n"
            '        return\n'
            '    while True:\n'
            "        kind = (await receive())['type']\n"
            "        if kind.startswith('lifespan'):\n"
            "            await send({'type': kind + '.complete'})\n"
            "            if kind == 'lifespan.shutdown':\n"
            '                return\n'
            "        elif kind == 'websocket.connect':\n"
            "            log('ws ' + str(main))\n"
            "            await send({'type': 'websocket.accept'})\n"
            "        elif kind == 'websocket.disconnect':\n"
            "            log('ws disconnect')\n"
            '            return\n'
        )

    assert 'success' in client.conf(
        {
            'listeners': {'*:8080': {'pass': 'applications/ws_threads'}},
            'applications': {
                'ws_threads': {
                    'type': client.get_application_type(),
                    'processes': 1,
                    'threads': 2,
                    'path': app_dir,
                    'working_directory': app_dir,
                    'module': 'asgi',
                    'protocol': 'asgi',
                }
            },
        }
    )

    def read():
        with open(f'{app_dir}/log', encoding='utf-8') as f:
            return f.read().split('\n')

    # Block the main thread with a request, so the other thread takes the
    # upgrade.  A request that the other thread takes is answered at once.
    open(f'{app_dir}/log', 'w').close()
    os.chmod(f'{app_dir}/log', 0o666)

    for _ in range(100):
        http = _connect()
        _send(http, 'x', close=True)
        time.sleep(0.1)

        if 'main is busy' in read():
            break

        _recv_until_eof(http)
        http.close()

    assert 'main is busy' in read(), 'a request on the main thread'

    resp, sock, _ = ApplicationWebsocket().upgrade()
    assert resp['status'] == 101, 'upgrade'
    assert 'ws False' in read(), 'WebSocket on the second thread'

    # The main thread is idle again.
    _recv_until_eof(http)
    http.close()

    os.kill(unit_pid, signal.SIGQUIT)

    try:
        assert unit_instance['process'].wait(15) == 0, 'exit code'

    except subprocess.TimeoutExpired:
        pytest.fail('unitd still runs after a graceful quit')

    finally:
        sock.close()
