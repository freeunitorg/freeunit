import socket

import pytest

from unit.applications.lang.go import ApplicationGo
from unit.stream import dechunk, leave, open_stream, read_all, wait_active

prerequisites = {'modules': {'go': 'all'}}

client = ApplicationGo()


@pytest.mark.parametrize('reset', [False, True], ids=['fin', 'rst'])
@pytest.mark.parametrize('path', ['/quiet', '/noisy'])
def test_go_client_abort(path, reset, wait_for_record):
    client.load('client_abort')

    sock, _ = open_stream(client, url=path)
    leave(sock, reset)

    assert wait_for_record(rf'{path} context: context canceled') is not None
    assert wait_active(client, 'client_abort', 0)


def test_go_client_abort_timeout(wait_for_record):
    client.load('client_abort')

    assert 'success' in client.conf(
        {'timeout': 1}, 'applications/client_abort/limits'
    )

    sock, data = open_stream(client, url='/quiet')

    assert wait_for_record(r'/quiet context: context canceled') is not None
    assert not read_all(sock, data).endswith(b'0\r\n\r\n')


def test_go_client_abort_half_close(wait_for_record):
    client.load('client_abort')

    sock, data = open_stream(client, url='/slow')
    sock.shutdown(socket.SHUT_WR)

    _, body = read_all(sock, data).split(b'\r\n\r\n', 1)

    assert dechunk(body) == (b'data: hello\n\ndata: end\n\n', b'')
    assert wait_for_record(r'/slow context: <nil>') is not None


def test_go_client_abort_outlive(wait_for_record):
    client.load('client_abort')

    # The end of the handler does not cancel the context, as before.
    sock, data = open_stream(client, url='/outlive', until=b'0\r\n\r\n')
    leave(sock)

    assert wait_for_record(r'/outlive context: <nil>') is not None


def test_go_client_abort_many(findall):
    client.load('client_abort')

    # The memory of an ended request serves the next one.
    for ended in (10, 30, 50):
        socks = [open_stream(client, url='/quiet')[0] for _ in range(20)]

        for sock in socks[::2]:
            leave(sock)

        assert wait_active(client, 'client_abort', 10), 'only those that left'
        assert len(findall(r'/quiet context: context canceled')) == ended

        for sock in socks[1::2]:
            leave(sock)

        assert wait_active(client, 'client_abort', 0)
