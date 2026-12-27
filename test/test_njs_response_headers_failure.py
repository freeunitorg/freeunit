"""A "response_headers" template that fails.

The client gets status 500 instead of the response.  The response of the
application or of the proxied server must be released then.
"""

import socket
import threading

import pytest

from unit.applications.lang.python import ApplicationPython
from unit import port as port_map

prerequisites = {'modules': {'njs': 'any', 'python': 'any'}}

client = ApplicationPython()

# It fails if the request has no argument "a".
HEADERS = {'X-Length': '`${args.a.length}`'}


@pytest.fixture(autouse=True)
def setup_method_fixture(skip_alert):
    skip_alert(r'js exception')


def test_njs_response_headers_failure_app():
    # One shared memory segment has 640 chunks.  Each response takes one.
    client.load('header_then_body_small', processes=1, limits={'shm': 1})

    assert 'success' in client.conf(
        {
            'listeners': {'*:8080': {'pass': 'routes'}},
            'routes': [
                {
                    'action': {
                        'pass': 'applications/header_then_body_small',
                        'response_headers': HEADERS,
                    }
                }
            ],
            'applications': client.conf_get('applications'),
        }
    )

    assert client.get(url='/?a=1')['status'] == 200

    for i in range(700):
        assert client.get(read_timeout=5).get('status') == 500, f'request {i}'

    assert client.get(url='/?a=1')['status'] == 200


def test_njs_response_headers_failure_proxy():
    closed = []

    def upstream(server):
        sock, _ = server.accept()

        with sock:
            sock.settimeout(5)
            sock.recv(65536)
            sock.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n')

            try:
                closed.append(sock.recv(1) == b'')
            except socket.timeout:
                closed.append(False)

    upstream_port = port_map.port(8081)
    server = socket.create_server(('127.0.0.1', upstream_port))

    with server:
        thread = threading.Thread(target=upstream, args=(server,))
        thread.start()

        assert 'success' in client.conf(
            {
                'listeners': {'*:8080': {'pass': 'routes'}},
                'routes': [
                    {
                        'action': {
                            'proxy': 'http://127.0.0.1:8081',
                            'response_headers': HEADERS,
                        }
                    }
                ],
            }
        )

        sock = client.get(no_recv=True)
        sock.settimeout(4)

        resp = b''
        while True:
            data = sock.recv(4096)
            if not data:
                break
            resp += data

        sock.close()
        thread.join()

    assert resp.startswith(b'HTTP/1.1 500 '), 'status'
    assert closed == [True], 'upstream connection closed'
