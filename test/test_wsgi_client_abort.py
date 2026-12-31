import socket
import time

import pytest

from unit.applications.lang.python import ApplicationPython
from unit.stream import dechunk, leave, open_stream, read_all, wait_active

prerequisites = {'modules': {'python': 'all'}}

client = ApplicationPython()

WARNING = r'\[warn\].*"ignore_client_abort"'


@pytest.fixture
def wait_for_count(findall):
    """Wait until the log has the line this number of times.

    The router can count a request as ended while its application runs on, so
    the status does not tell that the worker is free.
    """

    def _wait(pattern, count):
        for _ in range(50):
            if len(findall(pattern)) >= count:
                break

            time.sleep(0.1)

        return len(findall(pattern)) == count

    return _wait


@pytest.mark.parametrize('reset', [False, True], ids=['fin', 'rst'])
@pytest.mark.parametrize('path', ['/late', '/noisy', '/iterable'])
def test_wsgi_client_abort(path, reset, findall, wait_for_count):
    client.load('client_abort', ignore_client_abort=False)

    # The second request runs in the same process, and starts afresh.
    for count in (1, 2):
        sock, _ = open_stream(client, url=path)
        leave(sock, reset)

        assert wait_for_count(rf'{path} closed', count)
        assert wait_active(client, 'client_abort', 0)

    assert client.get(url='/')['body'] == 'body', 'next request'

    if path == '/iterable':
        assert wait_for_count(rf'{path} close\(\) call 1', 2)
        assert not findall(rf'{path} close\(\) call 2')

    assert not findall(rf'{path} complete')
    assert not findall(WARNING)


@pytest.mark.parametrize('ignore', [None, True], ids=['default', 'ignore'])
def test_wsgi_client_abort_run_on(ignore, findall, wait_for_count):
    kwargs = {} if ignore is None else {'ignore_client_abort': ignore}

    client.load('client_abort', **kwargs)

    # The application runs to its end, as before the option.
    for count in (1, 2):
        sock, _ = open_stream(client, url='/noisy')
        leave(sock)

        assert wait_for_count(r'/noisy complete', count)

    assert not findall(r'/noisy closed')

    # Only the default will change, and one line for a process is enough.
    assert len(findall(WARNING)) == (1 if ignore is None else 0)


def test_wsgi_client_abort_write(findall, wait_for_record):
    client.load('client_abort', ignore_client_abort=False)

    sock, _ = open_stream(client, url='/write')
    leave(sock)

    assert wait_for_record(r'/write complete') is not None
    assert not findall(r'Traceback')


@pytest.mark.parametrize('http_10', [False, True])
def test_wsgi_client_abort_half_close(http_10, wait_for_record):
    client.load('client_abort', ignore_client_abort=False)

    kwargs = {'http_10': True} if http_10 else {}

    sock, data = open_stream(client, url='/late', **kwargs)
    sock.shutdown(socket.SHUT_WR)

    _, body = read_all(sock, data).split(b'\r\n\r\n', 1)

    if not http_10:
        body, rest = dechunk(body)
        assert rest == b''

    assert body == (
        b'data: hello\n\ndata: more\n\n' + b'data: tick\n\n' * 20
    ), 'whole response'
    assert wait_for_record(r'/late complete') is not None


def test_wsgi_client_abort_timeout(wait_for_record):
    client.load(
        'client_abort', ignore_client_abort=False, limits={'timeout': 1}
    )

    # The router ends the response in its pause.  The next part ends the app.
    sock, data = open_stream(client, url='/pause')

    assert not read_all(sock, data).endswith(b'0\r\n\r\n')
    assert wait_for_record(r'/pause closed') is not None
    assert wait_active(client, 'client_abort', 0)


def test_wsgi_client_abort_threads(wait_for_count):
    client.load(
        'client_abort', ignore_client_abort=False, threads=4, processes=1
    )

    for count in (4, 8, 12):
        socks = [open_stream(client, url='/noisy')[0] for _ in range(4)]

        for sock in socks:
            leave(sock)

        assert wait_for_count(r'/noisy closed', count)


@pytest.mark.parametrize('value', ['"yes"', '1'])
def test_wsgi_client_abort_invalid(value):
    client.load('client_abort')

    assert 'error' in client.conf(
        value, 'applications/client_abort/ignore_client_abort'
    )
