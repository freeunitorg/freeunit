import socket
import struct
import time


def open_stream(client, until=b'hello', **kwargs):
    """Send a request, and read until the first part of a streamed response."""
    sock = client.get(no_recv=True, connection_close=False, **kwargs)
    sock.settimeout(10)

    data = b''
    while until not in data:
        part = sock.recv(4096)
        assert part, f'stream ended early: {data}'
        data += part

    return sock, data


def leave(sock, reset=False):
    """Close the socket: with FIN, or with RST."""
    if reset:
        sock.setsockopt(
            socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0)
        )

    sock.close()


def read_all(sock, data=b''):
    while True:
        part = sock.recv(4096)
        if not part:
            sock.close()
            return data

        data += part


def dechunk(data):
    """Decode a chunked body strictly; return it and the bytes behind it."""
    body = b''

    while True:
        size, data = data.split(b'\r\n', 1)
        size = int(size, 16)

        body += data[:size]
        assert data[size : size + 2] == b'\r\n', 'end of chunk'
        data = data[size + 2 :]

        if size == 0:
            return body, data


def wait_active(client, app, active):
    """Wait until the application has this number of active requests."""
    for _ in range(50):
        status = client.conf_get(f'/status/applications/{app}')
        if status['requests']['active'] == active:
            return True

        time.sleep(0.1)

    return False
