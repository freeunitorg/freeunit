"""The proxy reads the response body a limited amount ahead of the client.

At the limit the completion of a buffer that is sent to the client starts the
next read from the upstream.  If a read is lost, the transfer stops for good.
A body below the limit is read to the end at once, so a slow client does not
hold the upstream connection.
"""

import hashlib
import random
import socket
import ssl
import threading
import time

import pytest

from conftest import _count_fds, pid_by_name
from unit import port as port_map
from unit.applications.tls import ApplicationTLS

prerequisites = {'modules': {'openssl': 'any'}}

client = ApplicationTLS()

TLS_PORT = port_map.port(8081)

PIECE = 64 * 1024
SIZE = 32 * 1024 * 1024

# Less than the proxy reads ahead of the client.  The socket buffers can also
# take it, so this checks the whole transfer and not the limit alone.
SMALL = 512 * 1024

# More than the socket buffers of both connections can hold.
LIMIT = 16 * 1024 * 1024


def body_piece(n):
    """Return part "n" of the body.  No two parts are equal."""
    return random.Random(n).randbytes(PIECE)


class Upstream(threading.Thread):
    """Answers each connection with a body of "size" bytes."""

    def __init__(self, framing, joined, size=SIZE):
        super().__init__(daemon=True)

        self.framing = framing
        self.joined = joined
        self.size = size
        self.sent = 0
        self.ended = 0
        self.sock = socket.create_server(('127.0.0.1', 0))
        self.sock.settimeout(60)

    def run(self):
        while True:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return

            threading.Thread(
                target=self.answer, args=(conn,), daemon=True
            ).start()

    def answer(self, conn):
        header = {
            'length': f'Content-Length: {self.size}\r\n',
            'chunked': 'Transfer-Encoding: chunked\r\n',
            'close': '',
        }[self.framing]
        header = f'HTTP/1.1 200 OK\r\n{header}\r\n'.encode()

        def framed(n):
            piece = body_piece(n)
            if self.framing == 'chunked':
                return b'%x\r\n' % PIECE + piece + b'\r\n'

            return piece

        with conn:
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 65536)
            conn.recv(65536)

            try:
                first = framed(0)

                if self.joined:
                    # The body starts in the segment of the header.
                    conn.sendall(header + first[:1000])
                    first = first[1000:]
                else:
                    conn.sendall(header)

                time.sleep(0.1)

                conn.sendall(first)
                self.sent += PIECE

                for n in range(1, self.size // PIECE):
                    conn.sendall(framed(n))
                    self.sent += PIECE

                if self.framing == 'chunked':
                    conn.sendall(b'0\r\n\r\n')

                if self.framing != 'close':
                    # The proxy closes the connection after the whole body.
                    conn.settimeout(60)
                    conn.recv(1)

            except OSError:
                pass

        self.ended += 1


@pytest.fixture
def upstream(request):
    server = Upstream(*request.param)
    server.start()

    client.certificate()

    port = server.sock.getsockname()[1]
    listener = {"pass": "routes"}
    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": listener,
                "*:8081": {**listener, "tls": {"certificate": "default"}},
            },
            "routes": [
                {"action": {"proxy": f'http://127.0.0.1:{port}'}}
            ],
        }
    ), 'proxy configuration'

    yield server

    # close() alone does not wake the thread in accept().
    try:
        server.sock.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass

    server.sock.close()


def connect(tls=False):
    sock = socket.socket()
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
    sock.settimeout(20)
    sock.connect(('127.0.0.1', TLS_PORT if tls else port_map.port(8080)))

    if tls:
        context = ssl.create_default_context()
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
        sock = context.wrap_socket(sock)

    sock.sendall(b'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n')

    return sock


def steady(upstream, timeout=10):
    """Wait until the upstream sends no more and return what it has sent."""
    last = -1
    end = time.time() + timeout

    while time.time() < end:
        sent = upstream.sent
        if sent and sent == last:
            return sent

        last = sent
        time.sleep(0.4)

    return last


def read_body(sock, chunked):
    """Read until the end and return the size and the digest of the body."""
    digest = hashlib.sha256()
    size = 0

    with sock, sock.makefile('rb') as stream:
        assert stream.readline().split()[1] == b'200', 'status'

        line = None
        while line != b'\r\n':
            line = stream.readline()
            assert line, 'end of the header'

        while True:
            if chunked:
                length = int(stream.readline(), 16)
                data = stream.read(length)
                assert stream.readline() == b'\r\n', 'end of a chunk'
            else:
                data = stream.read(65536)

            if not data:
                return size, digest.hexdigest()

            digest.update(data)
            size += len(data)


def body_digest(size):
    digest = hashlib.sha256()

    for n in range(size // PIECE):
        digest.update(body_piece(n))

    return digest.hexdigest()


@pytest.mark.parametrize('tls', [False, True], ids=['plain', 'tls'])
@pytest.mark.parametrize(
    'upstream',
    [
        ('length', True),
        ('length', False),
        ('chunked', True),
        ('chunked', False),
        ('close', True),
    ],
    indirect=True,
    ids=lambda p: f'{p[0]}-{"joined" if p[1] else "apart"}',
)
def test_proxy_read_pace(upstream, tls):
    sock = connect(tls)

    assert steady(upstream) < LIMIT, 'the upstream waits for the client'

    # Without Content-Length, Unit sends the body in chunks.
    size, digest = read_body(sock, upstream.framing != 'length')

    assert size == SIZE, 'size'
    assert digest == body_digest(SIZE), 'digest'


@pytest.mark.parametrize(
    'upstream',
    [('length', True, SMALL), ('chunked', False, SMALL)],
    indirect=True,
)
def test_proxy_read_pace_small_body(upstream):
    sock = connect()

    end = time.time() + 10
    while not upstream.ended and time.time() < end:
        time.sleep(0.1)

    assert upstream.ended == 1, 'the client does not hold the upstream'

    size, digest = read_body(sock, upstream.framing != 'length')

    assert size == SMALL, 'size'
    assert digest == body_digest(SMALL), 'digest'


@pytest.mark.parametrize('upstream', [('length', True)], indirect=True)
def test_proxy_read_pace_send_timeout(upstream):
    assert 'success' in client.conf(
        {"http": {"send_timeout": 1}}, 'settings'
    ), 'send_timeout'

    start = time.monotonic()

    with connect():
        while not upstream.ended and time.monotonic() < start + 15:
            time.sleep(0.05)

        elapsed = time.monotonic() - start

        assert upstream.ended == 1, 'the upstream connection is closed'
        assert 0 < upstream.sent < LIMIT, 'the body is not read to the end'
        assert elapsed > 0.9, 'closed by the timeout'


@pytest.mark.parametrize(
    'upstream', [('length', True), ('chunked', True)], indirect=True
)
def test_proxy_read_pace_client_close(upstream):
    router = pid_by_name('unit: router')

    before = _count_fds(router)
    count = 10

    socks = [connect() for _ in range(count)]
    steady(upstream)

    for sock in socks:
        sock.close()

    end = time.time() + 15
    while (
        upstream.ended < count or _count_fds(router) > before
    ) and time.time() < end:
        time.sleep(0.1)

    assert upstream.ended == count, 'the upstream connections are closed'
    assert _count_fds(router) <= before, 'no descriptor is left'
    assert pid_by_name('unit: router') == router, 'router is alive'
