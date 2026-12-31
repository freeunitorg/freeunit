import socket

import pytest

from unit.applications.lang.node import ApplicationNode
from unit.stream import dechunk, leave, open_stream, read_all, wait_active

prerequisites = {'modules': {'node': 'all'}}

client = ApplicationNode()


@pytest.mark.parametrize('reset', [False, True], ids=['fin', 'rst'])
@pytest.mark.parametrize('path', ['/quiet', '/noisy'])
def test_node_client_abort(path, reset, wait_for_record, findall):
    client.load('client_abort')

    sock, _ = open_stream(client, url=path)
    leave(sock, reset)

    assert wait_for_record(rf'{path} res close true') is not None
    assert wait_for_record(rf'{path} req close') is not None

    # The application does not call end().
    assert wait_active(client, 'client_abort', 0), 'the request has ended'
    assert findall(rf'{path} res (finish|error)') == []

    assert client.get()['body'] == 'ok', 'the application works on'


def test_node_client_abort_ignore(wait_for_record, findall):
    client.load('client_abort')

    sock, _ = open_stream(client, url='/ignore')
    leave(sock)

    assert wait_for_record(r'/ignore res close true') is not None
    assert wait_for_record(r'/ignore end true') is not None
    assert wait_for_record(r'/ignore res finish') is not None
    assert findall(r'/ignore res error') == []
    assert client.get()['body'] == 'ok'


def test_node_client_abort_pipe(wait_for_record):
    client.load('client_abort')

    sock, _ = open_stream(client, url='/pipe')
    leave(sock)

    assert wait_for_record(r'/pipe res close true') is not None
    assert wait_for_record(r'/pipe src close') is not None
    assert wait_active(client, 'client_abort', 0)


def test_node_client_abort_body(wait_for_record):
    client.load('client_abort')

    size = 512 * 1024

    sock, _ = open_stream(client, url='/body', body=b'0' * size)
    leave(sock)

    assert wait_for_record(r'/body res close true') is not None
    assert wait_for_record(rf'/body body {size}\b') is not None
    assert wait_active(client, 'client_abort', 0)


def test_node_client_abort_paused_body(wait_for_record):
    client.load('client_abort')

    sock, _ = open_stream(client, url='/paused', body=b'0' * 512 * 1024)
    leave(sock)

    assert wait_for_record(r'/paused res close true') is not None
    assert wait_for_record(r'/paused res finish') is not None
    assert wait_for_record(r'/paused end') is not None
    assert wait_active(client, 'client_abort', 0)


def test_node_client_abort_listener_throws(wait_for_record):
    client.load('client_abort')

    sock, _ = open_stream(client, url='/throws')
    leave(sock)

    assert wait_for_record(r'/throws a listener fails') is not None
    assert wait_active(client, 'client_abort', 0)


def test_node_client_abort_websocket_headers(wait_for_record):
    # The application has no "upgrade" listener, so it gets a plain request.
    client.load('client_abort')

    sock, _ = open_stream(
        client,
        url='/quiet',
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': 'dGhlIHNhbXBsZSBub25jZQ==',
            'Sec-WebSocket-Version': '13',
        },
    )
    leave(sock)

    assert wait_for_record(r'/quiet res close true') is not None
    assert wait_active(client, 'client_abort', 0)


def test_node_client_abort_half_close(findall):
    client.load('client_abort')

    sock, data = open_stream(client, url='/slow')
    sock.shutdown(socket.SHUT_WR)

    head, body = read_all(sock, data).split(b'\r\n\r\n', 1)

    assert dechunk(body) == (b'data: hello\n\ndata: end\n\n', b'')
    assert findall(r'/slow res close') == []
