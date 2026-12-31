import socket

import pytest
from packaging import version

from unit.applications.lang.python import ApplicationPython
from unit.stream import dechunk, leave, open_stream, read_all, wait_active

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.7')}
}

client = ApplicationPython(load_module='asgi')

SLOW = b'data: hello\n\ndata: more\n\ndata: end\n\n'


@pytest.mark.parametrize('reset', [False, True], ids=['fin', 'rst'])
@pytest.mark.parametrize('path', ['/quiet', '/noisy'])
def test_asgi_client_abort(path, reset, wait_for_record):
    client.load('client_abort')

    sock, _ = open_stream(client, url=path)
    leave(sock, reset)

    assert wait_for_record(rf'{path} receive http\.disconnect') is not None
    assert wait_active(client, 'client_abort', 0), 'the worker is free'


def test_asgi_client_abort_unix_socket(temp_dir, wait_for_record):
    client.load('client_abort')

    addr = f'{temp_dir}/sock'

    assert 'success' in client.conf(
        {f'unix:{addr}': {'pass': 'applications/client_abort'}}, 'listeners'
    )

    sock, _ = open_stream(client, url='/quiet', sock_type='unix', addr=addr)
    leave(sock)

    assert wait_for_record(r'/quiet receive http\.disconnect') is not None


def test_asgi_client_abort_timeout(wait_for_record):
    client.load('client_abort', limits={'timeout': 1})

    sock, data = open_stream(client, url='/quiet')

    # The router closes the connection, and the application learns it.
    assert wait_for_record(r'/quiet receive http\.disconnect') is not None
    assert not read_all(sock, data).endswith(b'0\r\n\r\n')


def test_asgi_client_abort_body(wait_for_record):
    client.load('client_abort')

    # The body that came before the client left is not lost.
    sock, _ = open_stream(client, url='/body', body='0123456789')
    leave(sock)

    assert wait_for_record(r'/body receive http\.disconnect') is not None
    assert wait_for_record(r'/body receive http\.request 10') is not None


def test_asgi_client_abort_half_close():
    client.load('client_abort')

    sock, data = open_stream(client, url='/slow')
    sock.shutdown(socket.SHUT_WR)

    head, body = read_all(sock, data).split(b'\r\n\r\n', 1)

    assert dechunk(body) == (SLOW, b''), 'whole response'


def test_asgi_client_abort_half_close_http_10():
    client.load('client_abort')

    sock, data = open_stream(client, url='/slow', http_10=True)
    sock.shutdown(socket.SHUT_WR)

    head, body = read_all(sock, data).split(b'\r\n\r\n', 1)

    assert body == SLOW, 'whole response'


@pytest.mark.parametrize('half_close', [False, True])
def test_asgi_client_abort_pipeline(half_close):
    client.load('client_abort')

    sock, data = open_stream(client, url='/slow')

    # The bytes that come during a response are the next request.
    sock.sendall(b'GET / HTTP/1.1\r\nHost: localhost\r\n')
    sock.sendall(b'Connection: close\r\n\r\n')

    if half_close:
        sock.shutdown(socket.SHUT_WR)

    data = read_all(sock, data)

    for expected in (SLOW, b'data: hello\n\ndata: end\n\n'):
        head, data = data.split(b'\r\n\r\n', 1)
        assert head.startswith(b'HTTP/1.1 200'), 'status'

        body, data = dechunk(data)
        assert body == expected, 'body'

    assert data == b''


def test_asgi_client_abort_keepalive():
    client.load('client_abort')

    # The connection works on after a response that was watched.
    sock, data = open_stream(client, url='/')

    for _ in range(3):
        while not data.endswith(b'0\r\n\r\n'):
            data += sock.recv(4096)

        sock, data = open_stream(client, url='/', sock=sock)

    leave(sock)


def test_asgi_client_abort_threads(findall):
    client.load('client_abort', threads=4)

    socks = [open_stream(client, url='/quiet')[0] for _ in range(20)]

    for sock in socks[::2]:
        leave(sock)

    assert wait_active(client, 'client_abort', 10), 'only those that left'
    assert len(findall(r'receive http\.disconnect')) == 10

    for sock in socks[1::2]:
        leave(sock)


def test_asgi_client_abort_wsgi_option(wait_for_record):
    client.load('client_abort', module='asgi', ignore_client_abort=True)

    assert client.get()['status'] == 200, 'the process starts'
    assert wait_for_record(r'\[warn\].*"ignore_client_abort" has no effect')
