"""$response_header_* in the access log of a proxied response."""

import re
import socket
import threading
import time

from unit.applications.proto import ApplicationProto
from unit.option import option

client = ApplicationProto()

CLIENTS = 8


def upstream(sock, start_rest):
    def serve(conn):
        data = b''
        while b'\r\n\r\n' not in data:
            data += conn.recv(4096)

        name = data.split(b' ')[1].strip(b'/')

        conn.sendall(
            b'HTTP/1.1 200 OK\r\nX-Id: '
            + name
            + b'\r\nContent-Length: 20\r\n\r\n0123456789'
        )
        start_rest.wait(10)
        conn.sendall(b'0123456789')
        conn.close()

    while True:
        try:
            conn, _ = sock.accept()
        except OSError:
            return

        threading.Thread(target=serve, args=(conn,), daemon=True).start()


def test_proxy_access_log_response_header(wait_for_record):
    start_rest = threading.Event()

    # A free port of the system: this upstream needs no fixed number.
    sock = socket.socket()
    sock.bind(('127.0.0.1', 0))
    sock.listen(CLIENTS)
    port = sock.getsockname()[1]

    threading.Thread(
        target=upstream, args=(sock, start_rest), daemon=True
    ).start()

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"proxy": f"http://127.0.0.1:{port}"}}],
            "settings": {"listen_threads": 1},
            "access_log": {
                "path": f"{option.temp_dir}/access.log",
                "format": "uri=$uri id=$response_header_x_id end",
            },
        }
    )

    socks = []
    for i in range(CLIENTS):
        socks.append(client.get(url=f'/name{i}', no_recv=True))
        time.sleep(0.1)

    start_rest.set()

    for i in range(CLIENTS):
        record = wait_for_record(rf'uri=/name{i} id=.* end', 'access.log')

        assert record is not None, f'record {i}'
        assert re.search(rf'id=name{i} end', record.group()), f'header {i}'

    for conn in socks:
        conn.close()

    sock.close()
