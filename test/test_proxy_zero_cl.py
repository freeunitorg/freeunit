"""An upstream response with "Content-Length: 0".

Such a response is complete at the end of its header.  Bytes that the
upstream sends after it must not reach the client: on a keep-alive connection
the client would read them as the response to its next request.  The response
also must not wait until the upstream closes its connection.
"""

import socket
import threading
import time

import pytest

from unit import port as port_map
from unit.applications.proto import ApplicationProto

client = ApplicationProto()

UPSTREAM_PORT = port_map.port(7999)

EMPTY = b'HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n'
EXTRA = b'HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nEVIL'
SECOND = b'HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nsecond'

KEEP_ALIVE = {'Host': 'localhost', 'Connection': 'keep-alive'}

# How long the upstream keeps its connection open after an empty response.
HOLD = 3


def respond(conn):
    with conn:
        data = b''
        while b'\r\n\r\n' not in data:
            part = conn.recv(4096)
            if not part:
                return

            data += part

        path = data.split()[1]

        try:
            if path == b'/same':
                conn.sendall(EMPTY + EXTRA)

            elif path == b'/later':
                conn.sendall(EMPTY)
                time.sleep(0.3)
                conn.sendall(EXTRA)

            elif path == b'/open':
                conn.sendall(EMPTY)
                time.sleep(HOLD)

            else:
                conn.sendall(SECOND)

        except OSError:
            pass


@pytest.fixture(autouse=True)
def setup_method_fixture():
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(('127.0.0.1', UPSTREAM_PORT))
    sock.listen(16)

    def serve():
        while True:
            try:
                conn, _ = sock.accept()
            except OSError:
                return

            threading.Thread(target=respond, args=(conn,), daemon=True).start()

    threading.Thread(target=serve, daemon=True).start()

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {"action": {"proxy": f'http://127.0.0.1:{UPSTREAM_PORT}'}}
            ],
        }
    ), 'proxy configuration'

    yield

    sock.shutdown(socket.SHUT_RDWR)
    sock.close()


def read_for(sock, seconds):
    """Read until EOF, but not longer than the given time."""

    data = b''
    deadline = time.time() + seconds

    while time.time() < deadline:
        sock.settimeout(max(deadline - time.time(), 0.01))

        try:
            part = sock.recv(4096)
        except socket.timeout:
            break

        if not part:
            break

        data += part

    return data


@pytest.mark.parametrize('path', ['/same', '/later'])
def test_proxy_zero_cl_extra_bytes(path, skip_alert):
    skip_alert(r'upstream sent .* body bytes past Content-Length')

    sock = client.get(url=path, headers=KEEP_ALIVE, no_recv=True)
    data = read_for(sock, 1)
    sock.close()

    assert data.startswith(b'HTTP/1.1 200'), 'status'
    assert data.split(b'\r\n\r\n', 1)[1] == b'', 'no bytes after the header'


def test_proxy_zero_cl_upstream_open():
    start = time.time()

    sock = client.get(url='/open', headers=KEEP_ALIVE, no_recv=True)
    client.get(url='/second', headers=KEEP_ALIVE, sock=sock, no_recv=True)

    data = b''
    while b'second' not in data:
        part = sock.recv(4096)
        assert part, 'connection kept'
        data += part

    sock.close()

    assert data.count(b'HTTP/1.1 200') == 2, 'two responses'
    assert time.time() - start < HOLD - 1, 'does not wait for the close'
