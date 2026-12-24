import socket
import ssl
import threading
import time
from pathlib import Path

import pytest

from unit import port as port_map
from unit.applications.tls import ApplicationTLS
from unit.option import option

prerequisites = {'modules': {'openssl': 'any'}}

client = ApplicationTLS()

DOWNLOADS = 16


@pytest.fixture(autouse=True)
def setup_method_fixture():
    client.certificate()

    with Path(f'{option.temp_dir}/large').open('wb') as f:
        f.truncate(1024 * 1024 * 1024)

    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {
                    "pass": "routes/file",
                    "tls": {"certificate": "default"},
                },
                "*:8081": {"pass": "routes/return"},
            },
            "routes": {
                "file": [{"action": {"share": f'{option.temp_dir}/large'}}],
                "return": [{"action": {"return": 200}}],
            },
            "settings": {"listen_threads": 1},
            "applications": {},
        }
    )


def download():
    context = ssl.create_default_context()
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE

    sock = context.wrap_socket(
        socket.create_connection(('127.0.0.1', port_map.port(8080)), 30)
    )
    sock.sendall(b'GET / HTTP/1.1\r\nHost: localhost\r\n\r\n')

    # Nothing decrypts the response: the test only keeps the router busy.
    raw = socket.socket(fileno=sock.detach())
    raw.settimeout(30)

    return raw


def drain(sock):
    try:
        while sock.recv(1024 * 1024, socket.MSG_TRUNC):
            pass
    except OSError:
        pass


def test_tls_downloads_new_client():
    socks = []
    threads = []

    try:
        for _ in range(DOWNLOADS):
            socks.append(download())

        for sock in socks:
            thread = threading.Thread(target=drain, args=(sock,))
            thread.start()
            threads.append(thread)

        time.sleep(0.5)

        for _ in range(5):
            start = time.monotonic()
            assert client.get(port=8081)['status'] == 200
            wait = time.monotonic() - start

            assert wait < 3, 'a new client waits for the downloads'

        assert any(t.is_alive() for t in threads), 'downloads still run'

    finally:
        for sock in socks:
            sock.shutdown(socket.SHUT_RDWR)

        for thread in threads:
            thread.join()

        for sock in socks:
            sock.close()
