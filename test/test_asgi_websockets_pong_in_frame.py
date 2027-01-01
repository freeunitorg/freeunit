import select
import struct
import time

import pytest
from packaging import version

from unit.applications.lang.python import ApplicationPython
from unit.applications.websockets import ApplicationWebsocket

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.5')}
}

client = ApplicationPython(load_module='asgi')
ws = ApplicationWebsocket()

# libunit sends a frame longer than 10 MiB in several port messages.
SIZE = 40 * 1024 * 1024

ROUNDS = 5


def _read_frame(sock, data, ping):
    """
    Read one frame, and send a PING each millisecond while it is not complete.
    Returns the first byte and the payload.
    """
    deadline = time.time() + 30
    next_ping = 0
    size = None

    while size is None or len(data) < size:
        now = time.time()

        if now > deadline:
            pytest.fail('no complete frame')

        if ping and now >= next_ping:
            ws.frame_write(sock, ws.OP_PING, 'ping')
            next_ping = now + 0.001

        if select.select([sock], [], [], 0.001)[0]:
            chunk = sock.recv(1024 * 1024)
            assert chunk, 'connection closed'
            data += chunk

        if size is None and len(data) >= 10:
            start, size = 2, data[1]

            if size == 126:
                start, size = 4, struct.unpack('!H', data[2:4])[0]

            elif size == 127:
                start, size = 10, struct.unpack('!Q', data[2:10])[0]

            size += start

        elif size is None and len(data) >= 2 and data[1] <= 8:
            start = 2
            size = 2 + data[1]

    opcode = data[0]
    payload = bytes(data[start:size])
    del data[:size]

    return opcode, payload


def test_asgi_websockets_pong_in_frame():
    """
    The PONG of the router must wait for the end of the application's frame:
    a client reads the bytes in the middle of the frame as its payload.
    """
    client.load('websockets/send_large')

    for i in range(ROUNDS):
        _, sock, _ = ws.upgrade()
        data = bytearray()

        ws.frame_write(sock, ws.OP_TEXT, str(SIZE))

        while True:
            opcode, payload = _read_frame(sock, data, True)

            if opcode == 0x82:
                break

            # A PONG before the frame.
            assert (opcode, payload) == (0x8A, b'ping')

        assert len(payload) == SIZE
        assert payload.count(0) == SIZE, f'round {i}: foreign bytes'

        # The PONG that waited comes after the frame.
        assert _read_frame(sock, data, False) == (0x8A, b'ping')

        sock.close()
