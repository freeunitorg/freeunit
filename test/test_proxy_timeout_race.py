"""The end of a response header at the moment when proxy_timeout expires.

The event engine runs a timer up to 50 ms early, together with the I/O events
of the same event loop pass.  The read of the response header queues its
handler behind the handler of the timer.  The timer handler closes the
upstream connection and answers 504.  The read handler must then do nothing:
it used to call the ready handler of the error response, which is NULL, and
the router crashed.

The read timer guards the header only when the connect completes at once, so
the upstream listens on a UNIX socket.  The first part of the header has the
status line.  The test takes 60 seconds: proxy_timeout is not a setting.
"""

import os
import socket
import threading
import time

import pytest
from conftest import pid_by_name
from unit.applications.proto import ApplicationProto

client = ApplicationProto()

PROXY_TIMEOUT = 60

# When the rest of the header is sent, in seconds before the timeout.
EARLY = [0.04, 0.03, 0.025, 0.02, 0.01]


@pytest.mark.slow
def test_proxy_header_at_timeout(temp_dir):
    path = f'{temp_dir}/upstream.sock'

    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(path)
    os.chmod(path, 0o777)
    server.listen(16)

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"proxy": f'http://unix:{path}'}}],
        }
    ), 'proxy configuration'

    router = pid_by_name('unit: router')
    status = []

    def respond(conn, start, early):
        with conn:
            conn.recv(4096)
            conn.sendall(b'HTTP/1.1 200 OK\r\n')

            time.sleep(max(start + PROXY_TIMEOUT - early - time.time(), 0))

            try:
                conn.sendall(b'Content-Length: 2\r\n\r\nok')
                conn.recv(4096)
            except OSError:
                pass

    def request():
        status.append(
            client.get(read_timeout=PROXY_TIMEOUT + 10).get('status')
        )

    threads = []

    for early in EARLY:
        threads.append(threading.Thread(target=request))
        threads[-1].start()

        conn, _ = server.accept()
        threads.append(
            threading.Thread(target=respond, args=(conn, time.time(), early))
        )
        threads[-1].start()

        # One timer must not expire together with the next one.
        time.sleep(0.2)

    for thread in threads:
        thread.join()

    server.close()

    assert pid_by_name('unit: router') == router, 'router is alive'
    assert len(status) == len(EARLY), 'all requests are answered'
    assert set(status) <= {200, 504}, 'status'
