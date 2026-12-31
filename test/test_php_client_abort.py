import socket

import pytest

from unit.applications.lang.php import ApplicationPHP
from unit.stream import dechunk, leave, open_stream, read_all, wait_active

prerequisites = {'modules': {'php': 'all'}}

client = ApplicationPHP()


@pytest.mark.parametrize('reset', [False, True], ids=['fin', 'rst'])
@pytest.mark.parametrize('path', ['quiet', 'noisy'])
def test_php_client_abort(path, reset, wait_for_record):
    client.load('client_abort')

    # The second script runs in the same process, and starts afresh.
    for _ in range(2):
        sock, _ = open_stream(client, url=f'/?{path}')
        leave(sock, reset)

        assert (
            wait_for_record(rf'{path} aborted=1 status=1 after some')
            is not None
        )
        assert wait_active(client, 'client_abort', 0)


def test_php_client_abort_half_close(wait_for_record):
    client.load('client_abort')

    sock, data = open_stream(client, url='/?quiet')
    sock.shutdown(socket.SHUT_WR)

    head, body = read_all(sock, data).split(b'\r\n\r\n', 1)

    assert dechunk(body) == (b'data: hello\n\ndata: end\n\n', b'')
    assert wait_for_record(r'quiet aborted=0 status=0 after all') is not None
