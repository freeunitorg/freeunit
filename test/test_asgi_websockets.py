import os
import resource
import select
import socket
import struct
import time
from contextlib import contextmanager
from pathlib import Path

import pytest
from packaging import version

from conftest import pid_by_name
from unit.applications.lang.python import ApplicationPython
from unit.applications.websockets import ApplicationWebsocket
from unit.option import option
from unit.utils import waitforfiles
from unit import port as port_map

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.5')}
}

client = ApplicationPython(load_module='asgi')
ws = ApplicationWebsocket()


@pytest.fixture(autouse=True)
def setup_method_fixture(skip_alert):
    assert 'success' in client.conf(
        {'http': {'websocket': {'keepalive_interval': 0}}}, 'settings'
    ), 'clear keepalive_interval'

    skip_alert(r'socket close\(\d+\) failed')


def close_connection(sock):
    assert client.recvall(sock, read_timeout=0.1) == b'', 'empty soc'

    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())

    check_close(sock)


def check_close(sock, code=1000, no_close=False, frame=None):
    if frame is None:
        frame = ws.frame_read(sock)

    assert frame['fin'], 'close fin'
    assert frame['opcode'] == ws.OP_CLOSE, 'close opcode'
    assert frame['code'] == code, 'close code'

    if not no_close:
        sock.close()


def check_frame(frame, fin, opcode, payload, decode=True):
    if opcode == ws.OP_BINARY or not decode:
        data = frame['data']
    else:
        data = frame['data'].decode('utf-8')

    assert frame['fin'] == fin, 'fin'
    assert frame['opcode'] == opcode, 'opcode'
    assert data == payload, 'payload'


def test_asgi_websockets_handshake():
    client.load('websockets/mirror')

    resp, sock, key = ws.upgrade()
    sock.close()

    assert resp['status'] == 101, 'status'
    assert resp['headers']['Upgrade'] == 'websocket', 'upgrade'
    assert resp['headers']['Connection'] == 'Upgrade', 'connection'
    assert resp['headers']['Sec-WebSocket-Accept'] == ws.accept(key), 'key'

    # remove "mirror" application
    client.load('websockets/subprotocol')


def test_asgi_websockets_pipelined_frame():
    """A frame pipelined with the handshake reaches the application once."""
    client.load('websockets/mirror')

    key = ws.key()

    request = (
        'GET / HTTP/1.1\r\n'
        'Host: localhost\r\n'
        'Upgrade: websocket\r\n'
        'Connection: Upgrade\r\n'
        f'Sec-WebSocket-Key: {key}\r\n'
        'Sec-WebSocket-Version: 13\r\n'
        '\r\n'
    ).encode()

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.settimeout(5)

    try:
        sock.connect(('127.0.0.1', port_map.port(8080)))
        sock.sendall(request + ws.frame_to_send(ws.OP_TEXT, 'hello'))

        resp = b''

        while not resp.endswith(b'\r\n\r\n'):
            part = sock.recv(1)

            if not part:
                break

            resp += part

        assert resp.startswith(b'HTTP/1.1 101'), f'no 101: {resp[:300]!r}'
        assert b'Upgrade: websocket' in resp, f'no upgrade: {resp[:300]!r}'

        frame = ws.frame_read(sock, read_timeout=5)

        assert frame['opcode'] == ws.OP_TEXT, f'opcode: {frame}'
        assert frame['data'].decode('utf-8') == 'hello', f'echo: {frame}'

        # Exactly once: the next frame on the connection must be the echo of
        # a second, distinct message, not a second "hello" and not bytes of
        # a second HTTP response.  Then the close handshake must complete.
        ws.frame_write(sock, ws.OP_TEXT, 'second')

        frame = ws.frame_read(sock, read_timeout=5)

        assert frame['opcode'] == ws.OP_TEXT, f'opcode 2: {frame}'
        assert frame['data'].decode('utf-8') == 'second', f'echo 2: {frame}'

        close_connection(sock)

    finally:
        sock.close()


def test_asgi_websockets_close_then_exception():
    client.load('websockets/close_exception')

    # A coroutine exception must not turn an already queued close frame
    # into an RPC error that discards it.  The 4 MiB body is more than the
    # kernel socket buffers take at once, so the close frame is still in
    # the router's write queue when the exception arrives.  Repeat to
    # expose queue ordering.
    for _ in range(3):
        _, sock, _ = ws.upgrade()
        try:
            ws.frame_write(sock, ws.OP_TEXT, 'close')
            frame = ws.message_read(sock)
            assert frame['data'] == b'x' * (4 * 1024 * 1024), 'queued body'
            check_close(sock, 1008, no_close=True)
        finally:
            sock.close()


def test_asgi_websockets_disconnect_pending_receive(wait_for_record):
    client.load('websockets/disconnect_twice')

    # The client drops the connection while receive() waits.  That receive()
    # gets websocket.disconnect, and so does the next one at once.  send()
    # and close() do not fail.
    _, sock, _ = ws.upgrade()
    time.sleep(0.2)
    sock.close()

    assert (
        wait_for_record(
            r'disconnect: websocket.disconnect websocket.disconnect sent'
        )
        is not None
    ), 'state after disconnect'


def test_asgi_websockets_disconnect_send(wait_for_record):
    client.load('websockets/disconnect_send')

    # No receive() waits, so send() tells that the client left.
    _, sock, _ = ws.upgrade()
    sock.close()

    assert (
        wait_for_record(r'send: WebSocket disconnected') is not None
    ), 'send after disconnect'


def test_asgi_websockets_receive_overlap(wait_for_record):
    client.load('websockets/receive_overlap')

    # The newest receive() gets the message.  At the disconnect, the older
    # one that still waits gets it too.
    _, sock, _ = ws.upgrade()
    time.sleep(0.5)

    ws.frame_write(sock, ws.OP_TEXT, 'hello')
    check_frame(ws.frame_read(sock), True, ws.OP_TEXT, 'hello')

    sock.close()

    assert (
        wait_for_record(r'overlap: websocket.disconnect websocket.disconnect')
        is not None
    ), 'disconnect'


def test_asgi_websockets_receive_close_frame(wait_for_record):
    client.load('websockets/receive_close_frame')

    # The router reads nothing after a CLOSE frame, so this frame must end
    # each receive(): the waiting ones and a later one.
    for mode in ['wait', 'cancel']:
        _, sock, _ = ws.upgrade()
        ws.frame_write(sock, ws.OP_TEXT, mode)
        check_frame(ws.frame_read(sock), True, ws.OP_TEXT, 'ready')

        ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close(code=1003))
        check_close(sock, 1000, no_close=True)
        sock.close()

        assert (
            wait_for_record(rf'{mode}: \[1003, 1003, 1003\]') is not None
        ), mode


def test_asgi_websockets_receive_at_end(wait_for_record):
    client.load('websockets/receive_at_end')

    _, sock, _ = ws.upgrade()
    ws.frame_write(sock, ws.OP_TEXT, 'go')
    check_close(sock)

    assert (
        wait_for_record(r'end: websocket.disconnect websocket.disconnect')
        is not None
    ), 'receive at the end of the request'


def test_asgi_websockets_subprotocol():
    client.load('websockets/subprotocol')

    resp, sock, _ = ws.upgrade()
    sock.close()

    assert resp['status'] == 101, 'status'
    assert (
        resp['headers']['x-subprotocols'] == "('chat', 'phone', 'video')"
    ), 'subprotocols'
    assert resp['headers']['sec-websocket-protocol'] == 'chat', 'key'


def test_asgi_websockets_subprotocol_field_name():
    # Only a field named "Sec-WebSocket-Protocol" gives the subprotocols.
    client.load('websockets/subprotocol')

    resp, sock, _ = ws.upgrade(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': 'chat',
            'X-Websocket-Protoairzz': 'other',
            'Sec-WebSocket-Version': 13,
        }
    )
    sock.close()

    assert resp['status'] == 101, 'status'
    assert resp['headers']['x-subprotocols'] == "('chat',)", 'subprotocols'


def test_asgi_websockets_accept_header_iterator():
    client.load('websockets/accept_header_iterator')

    resp, sock, _ = ws.upgrade()
    sock.close()

    assert resp['status'] == 101, 'status'
    assert resp['headers']['x-iterator'] == 'value', 'header'


def test_asgi_websockets_subprotocol_utf8():
    client.load('websockets/subprotocol_utf8')

    resp, sock, _ = ws.upgrade()
    sock.close()

    # The header carries the UTF-8 bytes of the string, not its internal
    # UCS-2 bytes.
    assert resp['status'] == 101, 'status'
    assert (
        resp['headers']['sec-websocket-protocol'] == 'chat-\u0442'
    ), 'utf-8 subprotocol'


@pytest.mark.parametrize(
    'value, expect',
    [
        ('chat,', 'chat'),
        (',chat', 'chat'),
        ('chat,,phone', 'chat,phone'),
        ('chat,  ,phone', 'chat,phone'),
        (',', ''),
    ],
)
def test_asgi_websockets_subprotocol_empty_segment(value, expect):
    client.load('websockets/subprotocol_iter')

    # An empty Sec-WebSocket-Protocol segment -- from a leading, trailing or
    # doubled comma, or a comma then only spaces -- must not leave a NULL slot
    # in the scope['subprotocols'] tuple.  The app joins the tuple, touching
    # every slot, so a NULL one crashes the worker; an all-comma value shrinks
    # the tuple to empty.  Every shape the fix handles is pinned here, so a
    # narrower fix (e.g. one stripping only a trailing comma) is still caught.
    resp, sock, _ = ws.upgrade(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': value,
            'Sec-WebSocket-Version': 13,
        }
    )
    sock.close()

    assert resp['status'] == 101, 'status'
    assert resp['headers']['x-subprotocols'] == expect, 'no NULL slot'


def test_asgi_websockets_receive_invalid_utf8(findall, skip_alert):
    skip_alert(r'Failed to create Unicode for payload')

    client.load('websockets/receive_invalid_utf8')

    _, sock, _ = ws.upgrade()

    # A text frame that is not valid UTF-8 fails receive().  The module
    # clears the Python error before it gives the exception to the
    # application, so the application gets the exception and the call
    # to set_exception() succeeds.  The router does not check the UTF-8
    # of a frame with an RSV bit set, so RSV1 brings the bytes to the
    # module.
    ws.frame_write(sock, ws.OP_TEXT, b'\xff\xfe', rsv1=True)
    frame = ws.frame_read(sock)

    check_frame(frame, True, ws.OP_TEXT, 'RuntimeError')

    sock.close()

    assert findall(r'set_exception\' call failed') == [], 'set_exception'
    assert findall(r'SystemError') == [], 'no SystemError'


def test_asgi_websockets_mirror():
    client.load('websockets/mirror')

    message = 'blah'

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, message)
    frame = ws.frame_read(sock)

    assert message == frame['data'].decode('utf-8'), 'mirror'

    ws.frame_write(sock, ws.OP_TEXT, message)
    frame = ws.frame_read(sock)

    assert message == frame['data'].decode('utf-8'), 'mirror 2'

    sock.close()


def test_asgi_websockets_mirror_app_change():
    client.load('websockets/mirror')

    message = 'blah'

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, message)
    frame = ws.frame_read(sock)

    assert message == frame['data'].decode('utf-8'), 'mirror'

    client.load('websockets/subprotocol')

    ws.frame_write(sock, ws.OP_TEXT, message)
    frame = ws.frame_read(sock)

    assert message == frame['data'].decode('utf-8'), 'mirror 2'

    sock.close()


def test_asgi_websockets_no_mask():
    client.load('websockets/mirror')

    message = 'blah'

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, message, mask=False)

    frame = ws.frame_read(sock)

    assert frame['opcode'] == ws.OP_CLOSE, 'no mask opcode'
    assert frame['code'] == 1002, 'no mask close code'

    sock.close()


def test_asgi_websockets_fragmentation():
    client.load('websockets/mirror')

    message = 'blah'

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, message, fin=False)
    ws.frame_write(sock, ws.OP_CONT, ' ', fin=False)
    ws.frame_write(sock, ws.OP_CONT, message)

    frame = ws.frame_read(sock)

    assert f'{message} {message}' == frame['data'].decode(
        'utf-8'
    ), 'mirror framing'

    sock.close()


def test_asgi_websockets_length_long():
    client.load('websockets/mirror')

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', length=2**64 - 1)

    # 1002 - CLOSE_PROTOCOL_ERROR.  RFC 6455 §5.2 requires the
    # high bit of the 64-bit extended payload length to be 0; an
    # all-ones length is a protocol violation and gets rejected
    # before the policy-size check (1009 CLOSE_TOO_LARGE) runs.
    check_close(sock, 1002)


def test_asgi_websockets_frame_fragmentation_invalid():
    client.load('websockets/mirror')

    message = 'blah'

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_PING, message, fin=False)

    frame = ws.frame_read(sock)

    frame.pop('data')
    assert frame == {
        'fin': True,
        'rsv1': False,
        'rsv2': False,
        'rsv3': False,
        'opcode': ws.OP_CLOSE,
        'mask': 0,
        'code': 1002,
        'reason': 'Fragmented control frame',
    }, 'close frame'

    sock.close()


def test_asgi_websockets_large():
    client.load('websockets/mirror')

    message = '0123456789' * 300

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, message)

    # check_frame() asserts fin and opcode as well as the payload.  This
    # test used to read a second frame and concatenate it, which is how it
    # sat for 30s on every run: frame_read() fills frame['data'] whatever
    # the opcode is, the frame that eventually arrived was the zero-length
    # keepalive PING (websocket_conf.keepalive_interval,
    # src/nxt_router.c:2904), and appending b'' left the comparison true.
    #
    # The mirror echoes a message as one frame, so one read is right here.
    # test_node_websockets_large reads twice on purpose: it loads
    # websockets/mirror_fragmentation, whose app.js omits the
    # fragmentOutgoingMessages and fragmentationThreshold overrides that
    # websockets/mirror sets, so that server really does fragment.
    frame = ws.frame_read(sock)

    check_frame(frame, True, ws.OP_TEXT, message)

    sock.close()


def test_asgi_websockets_two_clients():
    client.load('websockets/mirror')

    message1 = 'blah1'
    message2 = 'blah2'

    _, sock1, _ = ws.upgrade()
    _, sock2, _ = ws.upgrade()

    ws.frame_write(sock1, ws.OP_TEXT, message1)
    ws.frame_write(sock2, ws.OP_TEXT, message2)

    frame1 = ws.frame_read(sock1)
    frame2 = ws.frame_read(sock2)

    assert message1 == frame1['data'].decode('utf-8'), 'client 1'
    assert message2 == frame2['data'].decode('utf-8'), 'client 2'

    sock1.close()
    sock2.close()


# FAIL https://tools.ietf.org/html/rfc6455#section-4.2.1
@pytest.mark.skip('not yet')
def test_asgi_websockets_handshake_upgrade_absent():
    client.load('websockets/mirror')

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        },
    )

    assert resp['status'] == 400, 'upgrade absent'


def test_asgi_websockets_handshake_case_insensitive():
    client.load('websockets/mirror')

    resp, sock, _ = ws.upgrade(
        headers={
            'Host': 'localhost',
            'Upgrade': 'WEBSOCKET',
            'Connection': 'UPGRADE',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        }
    )
    sock.close()

    assert resp['status'] == 101, 'status'


def test_asgi_websockets_handshake_connection_list():
    # Firefox sends "keep-alive, Upgrade" (nginx/unit PR 1550).  The
    # "Connection" value is a list of options, and "upgrade" is one of them.
    client.load('websockets/mirror')

    key = ws.key()
    resp, sock, _ = ws.upgrade(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'keep-alive, Upgrade',
            'Sec-WebSocket-Key': key,
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        }
    )

    assert resp['status'] == 101, 'status'
    assert resp['headers']['Connection'] == 'Upgrade', 'connection'
    assert resp['headers']['Sec-WebSocket-Accept'] == ws.accept(key), 'key'

    ws.frame_write(sock, ws.OP_TEXT, 'blah')
    frame = ws.frame_read(sock)
    sock.close()

    assert frame['data'].decode('utf-8') == 'blah', 'mirror'


@pytest.mark.skip('not yet')
def test_asgi_websockets_handshake_connection_absent():  # FAIL
    client.load('websockets/mirror')

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        },
        connection_close=False,
    )

    assert resp['status'] == 400, 'status'


def test_asgi_websockets_handshake_version_absent():
    client.load('websockets/mirror')

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': 'chat',
        },
    )

    assert resp['status'] == 426, 'status'


@pytest.mark.skip('not yet')
def test_asgi_websockets_handshake_key_invalid():
    client.load('websockets/mirror')

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': '!',
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        },
    )

    assert resp['status'] == 400, 'key length'

    key = ws.key()
    resp = client.get(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': [key, key],
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        },
    )

    assert (
        resp['status'] == 400
    ), 'key double'  # FAIL https://tools.ietf.org/html/rfc6455#section-11.3.1


def test_asgi_websockets_handshake_method_invalid():
    client.load('websockets/mirror')

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        },
    )

    assert resp['status'] == 400, 'status'


def test_asgi_websockets_handshake_http_10():
    client.load('websockets/mirror')

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        },
        http_10=True,
    )

    assert resp['status'] == 400, 'status'


def test_asgi_websockets_handshake_uri_invalid():
    client.load('websockets/mirror')

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Protocol': 'chat',
            'Sec-WebSocket-Version': 13,
        },
        url='!',
    )

    assert resp['status'] == 400, 'status'


def test_asgi_websockets_protocol_absent():
    client.load('websockets/mirror')

    key = ws.key()
    resp, sock, _ = ws.upgrade(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': key,
            'Sec-WebSocket-Version': 13,
        }
    )
    sock.close()

    assert resp['status'] == 101, 'status'
    assert resp['headers']['Upgrade'] == 'websocket', 'upgrade'
    assert resp['headers']['Connection'] == 'Upgrade', 'connection'
    assert resp['headers']['Sec-WebSocket-Accept'] == ws.accept(key), 'key'


# autobahn-testsuite
#
# The router validates the payload of a text message and the reason of a
# close frame as UTF-8 and fails the connection with 1007 when it is not.


def test_asgi_websockets_1_1_1__1_1_8():
    client.load('websockets/mirror')

    opcode = ws.OP_TEXT

    _, sock, _ = ws.upgrade()

    def check_length(length, chopsize=None):
        payload = '*' * length

        ws.frame_write(sock, opcode, payload, chopsize=chopsize)

        frame = ws.frame_read(sock)
        check_frame(frame, True, opcode, payload)

    check_length(0)  # 1_1_1
    check_length(125)  # 1_1_2
    check_length(126)  # 1_1_3
    check_length(127)  # 1_1_4
    check_length(128)  # 1_1_5
    check_length(65535)  # 1_1_6
    check_length(65536)  # 1_1_7
    check_length(65536, chopsize=997)  # 1_1_8

    close_connection(sock)


def test_asgi_websockets_1_2_1__1_2_8():
    client.load('websockets/mirror')

    opcode = ws.OP_BINARY

    _, sock, _ = ws.upgrade()

    def check_length(length, chopsize=None):
        payload = b'\xfe' * length

        ws.frame_write(sock, opcode, payload, chopsize=chopsize)
        frame = ws.frame_read(sock)

        check_frame(frame, True, opcode, payload)

    check_length(0)  # 1_2_1
    check_length(125)  # 1_2_2
    check_length(126)  # 1_2_3
    check_length(127)  # 1_2_4
    check_length(128)  # 1_2_5
    check_length(65535)  # 1_2_6
    check_length(65536)  # 1_2_7
    check_length(65536, chopsize=997)  # 1_2_8

    close_connection(sock)


def test_asgi_websockets_2_1__2_6():
    client.load('websockets/mirror')

    op_ping = ws.OP_PING
    op_pong = ws.OP_PONG

    _, sock, _ = ws.upgrade()

    def check_ping(payload, chopsize=None, decode=True):
        ws.frame_write(sock, op_ping, payload, chopsize=chopsize)
        frame = ws.frame_read(sock)

        check_frame(frame, True, op_pong, payload, decode=decode)

    check_ping('')  # 2_1
    check_ping('Hello, world!')  # 2_2
    check_ping(b'\x00\xff\xfe\xfd\xfc\xfb\x00\xff', decode=False)  # 2_3
    check_ping(b'\xfe' * 125, decode=False)  # 2_4
    check_ping(b'\xfe' * 125, chopsize=1, decode=False)  # 2_6

    close_connection(sock)

    # 2_5

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_PING, b'\xfe' * 126)
    check_close(sock, 1002)


def test_asgi_websockets_2_7__2_9():
    client.load('websockets/mirror')

    # 2_7

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_PONG, '')
    assert client.recvall(sock, read_timeout=0.1) == b'', '2_7'

    # 2_8

    ws.frame_write(sock, ws.OP_PONG, 'unsolicited pong payload')
    assert client.recvall(sock, read_timeout=0.1) == b'', '2_8'

    # 2_9

    payload = 'ping payload'

    ws.frame_write(sock, ws.OP_PONG, 'unsolicited pong payload')
    ws.frame_write(sock, ws.OP_PING, payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PONG, payload)

    close_connection(sock)


def test_asgi_websockets_2_10__2_11():
    client.load('websockets/mirror')

    # 2_10

    _, sock, _ = ws.upgrade()

    pings = [f'payload-{i}' for i in range(0, 10)]

    for payload in pings:
        ws.frame_write(sock, ws.OP_PING, payload)

    ws.pongs_read(sock, pings)

    # 2_11

    for payload in pings:
        ws.frame_write(sock, ws.OP_PING, payload, chopsize=1)

    ws.pongs_read(sock, pings)

    close_connection(sock)


def test_asgi_websockets_ping_pong_pending():
    client.load('websockets/mirror')

    # A client with a small receive buffer sends many PINGs and does not
    # read.  While a PONG is not sent, the router must keep only the PONG
    # for the most recent PING (RFC 6455 Section 5.5.3).  The connection
    # must stay open, and the last PING must get its PONG.

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    sock.connect(('127.0.0.1', port_map.port(8080)))

    _, sock, _ = ws.upgrade(sock=sock)

    pings = [f'{i:05}'.encode() * 25 for i in range(2000)]

    sock.sendall(b''.join(ws.frame_to_send(ws.OP_PING, p) for p in pings))

    answered = ws.pongs_read(sock, pings)

    assert answered[0] == 0, 'first ping answered'
    assert len(answered) < len(pings), 'pings not answered'

    message = 'still open'

    ws.frame_write(sock, ws.OP_TEXT, message)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, message)

    close_connection(sock)


@pytest.mark.skip('not yet')
def test_asgi_websockets_3_1__3_7():
    client.load('websockets/mirror')

    payload = 'Hello, world!'

    # 3_1

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload, rsv1=True)
    check_close(sock, 1002)

    # 3_2

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload)
    ws.frame_write(sock, ws.OP_TEXT, payload, rsv2=True)
    ws.frame_write(sock, ws.OP_PING, '')

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    check_close(sock, 1002, no_close=True)

    assert client.recvall(sock, read_timeout=0.1) == b'', 'empty 3_2'
    sock.close()

    # 3_3

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    ws.frame_write(sock, ws.OP_TEXT, payload, rsv1=True, rsv2=True)

    check_close(sock, 1002, no_close=True)

    assert client.recvall(sock, read_timeout=0.1) == b'', 'empty 3_3'
    sock.close()

    # 3_4

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload, chopsize=1)
    ws.frame_write(sock, ws.OP_TEXT, payload, rsv3=True, chopsize=1)
    ws.frame_write(sock, ws.OP_PING, '')

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    check_close(sock, 1002, no_close=True)

    assert client.recvall(sock, read_timeout=0.1) == b'', 'empty 3_4'
    sock.close()

    # 3_5

    _, sock, _ = ws.upgrade()

    ws.frame_write(
        sock,
        ws.OP_BINARY,
        b'\x00\xff\xfe\xfd\xfc\xfb\x00\xff',
        rsv1=True,
        rsv3=True,
    )

    check_close(sock, 1002)

    # 3_6

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_PING, payload, rsv2=True, rsv3=True)

    check_close(sock, 1002)

    # 3_7

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CLOSE, payload, rsv1=True, rsv2=True, rsv3=True)

    check_close(sock, 1002)


def test_asgi_websockets_4_1_1__4_2_5():
    client.load('websockets/mirror')

    payload = 'Hello, world!'

    # 4_1_1

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, 0x03, '')
    check_close(sock, 1002)

    # 4_1_2

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, 0x04, 'reserved opcode payload')
    check_close(sock, 1002)

    # 4_1_3

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    ws.frame_write(sock, 0x05, '')
    ws.frame_write(sock, ws.OP_PING, '')

    check_close(sock, 1002)

    # 4_1_4

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    ws.frame_write(sock, 0x06, payload)
    ws.frame_write(sock, ws.OP_PING, '')

    check_close(sock, 1002)

    # 4_1_5

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload, chopsize=1)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    ws.frame_write(sock, 0x07, payload, chopsize=1)
    ws.frame_write(sock, ws.OP_PING, '')

    check_close(sock, 1002)

    # 4_2_1

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, 0x0B, '')
    check_close(sock, 1002)

    # 4_2_2

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, 0x0C, 'reserved opcode payload')
    check_close(sock, 1002)

    # 4_2_3

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    ws.frame_write(sock, 0x0D, '')
    ws.frame_write(sock, ws.OP_PING, '')

    check_close(sock, 1002)

    # 4_2_4

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    ws.frame_write(sock, 0x0E, payload)
    ws.frame_write(sock, ws.OP_PING, '')

    check_close(sock, 1002)

    # 4_2_5

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, payload, chopsize=1)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    ws.frame_write(sock, 0x0F, payload, chopsize=1)
    ws.frame_write(sock, ws.OP_PING, '')

    check_close(sock, 1002)


def test_asgi_websockets_5_1__5_20():
    client.load('websockets/mirror')

    # 5_1

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_PING, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True)
    check_close(sock, 1002)

    # 5_2

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_PONG, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True)
    check_close(sock, 1002)

    # 5_3

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, 'fragment1fragment2')

    # 5_4

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    assert client.recvall(sock, read_timeout=0.1) == b'', '5_4'
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, 'fragment1fragment2')

    # 5_5

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False, chopsize=1)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True, chopsize=1)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, 'fragment1fragment2')

    # 5_6

    ping_payload = 'ping payload'

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_PING, ping_payload)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PONG, ping_payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, 'fragment1fragment2')

    # 5_7

    ping_payload = 'ping payload'

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    assert client.recvall(sock, read_timeout=0.1) == b'', '5_7'

    ws.frame_write(sock, ws.OP_PING, ping_payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PONG, ping_payload)

    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, 'fragment1fragment2')

    # 5_8

    ping_payload = 'ping payload'

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False, chopsize=1)
    ws.frame_write(sock, ws.OP_PING, ping_payload, chopsize=1)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True, chopsize=1)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PONG, ping_payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, 'fragment1fragment2')

    # 5_9

    ws.frame_write(sock, ws.OP_CONT, 'non-continuation payload', fin=True)
    ws.frame_write(sock, ws.OP_TEXT, 'Hello, world!', fin=True)
    check_close(sock, 1002)

    # 5_10

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CONT, 'non-continuation payload', fin=True)
    ws.frame_write(sock, ws.OP_TEXT, 'Hello, world!', fin=True)
    check_close(sock, 1002)

    # 5_11

    _, sock, _ = ws.upgrade()

    ws.frame_write(
        sock,
        ws.OP_CONT,
        'non-continuation payload',
        fin=True,
        chopsize=1,
    )
    ws.frame_write(sock, ws.OP_TEXT, 'Hello, world!', fin=True, chopsize=1)
    check_close(sock, 1002)

    # 5_12

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CONT, 'non-continuation payload', fin=False)
    ws.frame_write(sock, ws.OP_TEXT, 'Hello, world!', fin=True)
    check_close(sock, 1002)

    # 5_13

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CONT, 'non-continuation payload', fin=False)
    ws.frame_write(sock, ws.OP_TEXT, 'Hello, world!', fin=True)
    check_close(sock, 1002)

    # 5_14

    _, sock, _ = ws.upgrade()

    ws.frame_write(
        sock,
        ws.OP_CONT,
        'non-continuation payload',
        fin=False,
        chopsize=1,
    )
    ws.frame_write(sock, ws.OP_TEXT, 'Hello, world!', fin=True, chopsize=1)
    check_close(sock, 1002)

    # 5_15

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=True)
    ws.frame_write(sock, ws.OP_CONT, 'fragment3', fin=False)
    ws.frame_write(sock, ws.OP_TEXT, 'fragment4', fin=True)

    frame = ws.frame_read(sock)

    if frame['opcode'] == ws.OP_TEXT:
        check_frame(frame, True, ws.OP_TEXT, 'fragment1fragment2')
        frame = None

    check_close(sock, 1002, frame=frame)

    # 5_16

    _, sock, _ = ws.upgrade()

    for _ in range(0, 2):
        ws.frame_write(sock, ws.OP_CONT, 'fragment1', fin=False)
        ws.frame_write(sock, ws.OP_TEXT, 'fragment2', fin=False)
        ws.frame_write(sock, ws.OP_CONT, 'fragment3', fin=True)
    check_close(sock, 1002)

    # 5_17

    _, sock, _ = ws.upgrade()

    for _ in range(0, 2):
        ws.frame_write(sock, ws.OP_CONT, 'fragment1', fin=True)
        ws.frame_write(sock, ws.OP_TEXT, 'fragment2', fin=False)
        ws.frame_write(sock, ws.OP_CONT, 'fragment3', fin=True)
    check_close(sock, 1002)

    # 5_18

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_TEXT, 'fragment2')
    check_close(sock, 1002)

    # 5_19

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=False)
    ws.frame_write(sock, ws.OP_PING, 'pongme 1!')

    time.sleep(1)

    ws.frame_write(sock, ws.OP_CONT, 'fragment3', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment4', fin=False)
    ws.frame_write(sock, ws.OP_PING, 'pongme 2!')
    ws.frame_write(sock, ws.OP_CONT, 'fragment5')

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PONG, 'pongme 1!')

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PONG, 'pongme 2!')

    check_frame(
        ws.frame_read(sock),
        True,
        ws.OP_TEXT,
        'fragment1fragment2fragment3fragment4fragment5',
    )

    # 5_20

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment2', fin=False)
    ws.frame_write(sock, ws.OP_PING, 'pongme 1!')

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PONG, 'pongme 1!')

    time.sleep(1)

    ws.frame_write(sock, ws.OP_CONT, 'fragment3', fin=False)
    ws.frame_write(sock, ws.OP_CONT, 'fragment4', fin=False)
    ws.frame_write(sock, ws.OP_PING, 'pongme 2!')

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PONG, 'pongme 2!')

    assert client.recvall(sock, read_timeout=0.1) == b'', '5_20'
    ws.frame_write(sock, ws.OP_CONT, 'fragment5')

    check_frame(
        ws.frame_read(sock),
        True,
        ws.OP_TEXT,
        'fragment1fragment2fragment3fragment4fragment5',
    )

    close_connection(sock)


def test_asgi_websockets_6_1_1__6_4_4():
    client.load('websockets/mirror')

    # 6_1_1

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, '')
    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, '')

    # 6_1_2

    ws.frame_write(sock, ws.OP_TEXT, '', fin=False)
    ws.frame_write(sock, ws.OP_CONT, '', fin=False)
    ws.frame_write(sock, ws.OP_CONT, '')

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, '')

    # 6_1_3

    payload = 'middle frame payload'

    ws.frame_write(sock, ws.OP_TEXT, '', fin=False)
    ws.frame_write(sock, ws.OP_CONT, payload, fin=False)
    ws.frame_write(sock, ws.OP_CONT, '')

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    # 6_2_1

    payload = 'Hello-µ@ßöäüàá-UTF-8!!'

    ws.frame_write(sock, ws.OP_TEXT, payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    # 6_2_2

    ws.frame_write(sock, ws.OP_TEXT, payload[:12], fin=False)
    ws.frame_write(sock, ws.OP_CONT, payload[12:])

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    # 6_2_3

    ws.message(sock, ws.OP_TEXT, payload, fragmention_size=1)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    # 6_2_4

    payload = '\xce\xba\xe1\xbd\xb9\xcf\x83\xce\xbc\xce\xb5'

    ws.message(sock, ws.OP_TEXT, payload, fragmention_size=1)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    close_connection(sock)

    # 6_3_1

    _, sock, _ = ws.upgrade()

    # Raw bytes: written as str these would be encoded to valid UTF-8.
    payload_1 = b'\xce\xba\xe1\xbd\xb9\xcf\x83\xce\xbc\xce\xb5'
    payload_2 = b'\xed\xa0\x80'
    payload_3 = b'\x65\x64\x69\x74\x65\x64'

    payload = payload_1 + payload_2 + payload_3

    ws.message(sock, ws.OP_TEXT, payload)
    check_close(sock, 1007)

    # 6_3_2

    _, sock, _ = ws.upgrade()

    ws.message(sock, ws.OP_TEXT, payload, fragmention_size=1)
    check_close(sock, 1007)

    # A text message whose last frame ends inside a multi-byte sequence: the
    # frame is complete, the message is not valid UTF-8.

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, b'\xce')

    check_close(sock, 1007)


def test_asgi_websockets_7_1_1__7_5_1():
    client.load('websockets/mirror')

    # 7_1_1

    _, sock, _ = ws.upgrade()

    payload = "Hello World!"

    ws.frame_write(sock, ws.OP_TEXT, payload)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    close_connection(sock)

    # 7_1_2

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())
    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())

    check_close(sock)

    # 7_1_3

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())
    check_close(sock, no_close=True)

    ws.frame_write(sock, ws.OP_PING, '')
    assert client.recvall(sock, read_timeout=0.1) == b'', 'empty soc'

    sock.close()

    # 7_1_4

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())
    check_close(sock, no_close=True)

    ws.frame_write(sock, ws.OP_TEXT, payload)
    assert client.recvall(sock, read_timeout=0.1) == b'', 'empty soc'

    sock.close()

    # 7_1_5

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'fragment1', fin=False)
    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())
    check_close(sock, no_close=True)

    ws.frame_write(sock, ws.OP_CONT, 'fragment2')
    assert client.recvall(sock, read_timeout=0.1) == b'', 'empty soc'

    sock.close()

    # 7_1_6

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'BAsd7&jh23' * 26 * 2**10)
    ws.frame_write(sock, ws.OP_TEXT, payload)
    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())

    client.recvall(sock, read_timeout=1)

    ws.frame_write(sock, ws.OP_PING, '')
    assert client.recvall(sock, read_timeout=0.1) == b'', 'empty soc'

    sock.close()

    # 7_3_1

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CLOSE, '')
    check_close(sock)

    # 7_3_2

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CLOSE, 'a')
    check_close(sock, 1002)

    # 7_3_3

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())
    check_close(sock)

    # 7_3_4

    _, sock, _ = ws.upgrade()

    payload = ws.serialize_close(reason='Hello World!')

    ws.frame_write(sock, ws.OP_CLOSE, payload)
    check_close(sock)

    # 7_3_5

    _, sock, _ = ws.upgrade()

    payload = ws.serialize_close(reason='*' * 123)

    ws.frame_write(sock, ws.OP_CLOSE, payload)
    check_close(sock)

    # 7_3_6

    _, sock, _ = ws.upgrade()

    payload = ws.serialize_close(reason='*' * 124)

    ws.frame_write(sock, ws.OP_CLOSE, payload)
    check_close(sock, 1002)

    # 7_5_1

    _, sock, _ = ws.upgrade()

    # A raw reason: 0xed 0xa0 0x80 is a surrogate, which has no valid UTF-8
    # encoding.
    payload = ws.serialize_close() + b'\xce\xba\xe1\xbd\xb9\xcf' \
        b'\x83\xce\xbc\xce\xb5\xed\xa0\x80\x65\x64\x69\x74\x65\x64'

    ws.frame_write(sock, ws.OP_CLOSE, payload)
    check_close(sock, 1007)

    # A close reason that is valid UTF-8 but not ASCII is accepted.

    _, sock, _ = ws.upgrade()

    payload = ws.serialize_close() + b'\xce\xba'

    ws.frame_write(sock, ws.OP_CLOSE, payload)
    check_close(sock)


def test_asgi_websockets_7_7_X__7_9_X():
    client.load('websockets/mirror')

    valid_codes = [
        1000,
        1001,
        1002,
        1003,
        1007,
        1008,
        1009,
        1010,
        1011,
        3000,
        3999,
        4000,
        4999,
    ]

    invalid_codes = [0, 999, 1004, 1005, 1006, 1016, 1100, 2000, 2999]

    for code in valid_codes:
        _, sock, _ = ws.upgrade()

        payload = ws.serialize_close(code=code)

        ws.frame_write(sock, ws.OP_CLOSE, payload)
        check_close(sock)

    for code in invalid_codes:
        _, sock, _ = ws.upgrade()

        payload = ws.serialize_close(code=code)

        ws.frame_write(sock, ws.OP_CLOSE, payload)
        check_close(sock, 1002)


def test_asgi_websockets_7_13_1__7_13_2():
    client.load('websockets/mirror')

    # 7_13_1

    _, sock, _ = ws.upgrade()

    payload = ws.serialize_close(code=5000)

    ws.frame_write(sock, ws.OP_CLOSE, payload)
    check_close(sock, 1002)

    # 7_13_2

    _, sock, _ = ws.upgrade()

    payload = struct.pack('!I', 65536) + ''.encode('utf-8')

    ws.frame_write(sock, ws.OP_CLOSE, payload)
    check_close(sock, 1002)


@pytest.mark.skipif(not option.unsafe, reason='unsafe, long run')
def test_asgi_websockets_9_1_1__9_6_6(system):
    client.load('websockets/mirror')

    assert 'success' in client.conf(
        {
            'http': {
                'websocket': {
                    'max_frame_size': 33554432,
                    'keepalive_interval': 0,
                }
            }
        },
        'settings',
    ), 'increase max_frame_size and keepalive_interval'

    _, sock, _ = ws.upgrade()

    op_text = ws.OP_TEXT
    op_binary = ws.OP_BINARY

    def check_payload(opcode, length, chopsize=None):
        if opcode == ws.OP_TEXT:
            payload = '*' * length
        else:
            payload = b'*' * length

        ws.frame_write(sock, opcode, payload, chopsize=chopsize)
        frame = ws.frame_read(sock, read_timeout=ws.LARGE_MESSAGE_TIMEOUT)
        check_frame(frame, True, opcode, payload)

    def check_message(opcode, f_size):
        if opcode == ws.OP_TEXT:
            payload = '*' * 4 * 2**20
        else:
            payload = b'*' * 4 * 2**20

        ws.message(sock, opcode, payload, fragmention_size=f_size)
        frame = ws.frame_read(sock, read_timeout=ws.LARGE_MESSAGE_TIMEOUT)
        check_frame(frame, True, opcode, payload)

    check_payload(op_text, 64 * 2**10)  # 9_1_1
    check_payload(op_text, 256 * 2**10)  # 9_1_2
    check_payload(op_text, 2**20)  # 9_1_3
    check_payload(op_text, 4 * 2**20)  # 9_1_4
    check_payload(op_text, 8 * 2**20)  # 9_1_5
    check_payload(op_text, 16 * 2**20)  # 9_1_6

    check_payload(op_binary, 64 * 2**10)  # 9_2_1
    check_payload(op_binary, 256 * 2**10)  # 9_2_2
    check_payload(op_binary, 2**20)  # 9_2_3
    check_payload(op_binary, 4 * 2**20)  # 9_2_4
    check_payload(op_binary, 8 * 2**20)  # 9_2_5
    check_payload(op_binary, 16 * 2**20)  # 9_2_6

    if system not in ['Darwin', 'FreeBSD']:
        check_message(op_text, 64)  # 9_3_1
        check_message(op_text, 256)  # 9_3_2
        check_message(op_text, 2**10)  # 9_3_3
        check_message(op_text, 4 * 2**10)  # 9_3_4
        check_message(op_text, 16 * 2**10)  # 9_3_5
        check_message(op_text, 64 * 2**10)  # 9_3_6
        check_message(op_text, 256 * 2**10)  # 9_3_7
        check_message(op_text, 2**20)  # 9_3_8
        check_message(op_text, 4 * 2**20)  # 9_3_9

        check_message(op_binary, 64)  # 9_4_1
        check_message(op_binary, 256)  # 9_4_2
        check_message(op_binary, 2**10)  # 9_4_3
        check_message(op_binary, 4 * 2**10)  # 9_4_4
        check_message(op_binary, 16 * 2**10)  # 9_4_5
        check_message(op_binary, 64 * 2**10)  # 9_4_6
        check_message(op_binary, 256 * 2**10)  # 9_4_7
        check_message(op_binary, 2**20)  # 9_4_8
        check_message(op_binary, 4 * 2**20)  # 9_4_9

    check_payload(op_text, 2**20, chopsize=64)  # 9_5_1
    check_payload(op_text, 2**20, chopsize=128)  # 9_5_2
    check_payload(op_text, 2**20, chopsize=256)  # 9_5_3
    check_payload(op_text, 2**20, chopsize=512)  # 9_5_4
    check_payload(op_text, 2**20, chopsize=1024)  # 9_5_5
    check_payload(op_text, 2**20, chopsize=2048)  # 9_5_6

    check_payload(op_binary, 2**20, chopsize=64)  # 9_6_1
    check_payload(op_binary, 2**20, chopsize=128)  # 9_6_2
    check_payload(op_binary, 2**20, chopsize=256)  # 9_6_3
    check_payload(op_binary, 2**20, chopsize=512)  # 9_6_4
    check_payload(op_binary, 2**20, chopsize=1024)  # 9_6_5
    check_payload(op_binary, 2**20, chopsize=2048)  # 9_6_6

    close_connection(sock)


def test_asgi_websockets_10_1_1():
    client.load('websockets/mirror')

    _, sock, _ = ws.upgrade()

    payload = '*' * 65536

    ws.message(sock, ws.OP_TEXT, payload, fragmention_size=1300)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_TEXT, payload)

    close_connection(sock)


def check_mirror(sock, opcode, payload):
    """Read one message the mirror application echoed back.

    A refusal arrives as a CLOSE frame instead, and check_frame() decodes a
    TEXT body as UTF-8, so a 2-byte close body would surface as a
    UnicodeDecodeError rather than the close code.  Name the code.
    """
    frame = ws.frame_read(sock)

    assert frame['opcode'] != ws.OP_CLOSE, f"closed with {frame.get('code')}"

    check_frame(frame, True, opcode, payload)


def test_asgi_websockets_fragmented_message_over_1mb():
    client.load('websockets/mirror')

    _, sock, _ = ws.upgrade()

    # 2 MiB in 32 fragments of 64 KiB.  Every frame is far below the default
    # 1 MiB max_frame_size, so the router admits all of them; the module used
    # to sum them against a private per-message 1 MiB of its own.
    payload = '*' * 2 * 2**20

    ws.message(sock, ws.OP_TEXT, payload, fragmention_size=64 * 2**10)

    check_mirror(sock, ws.OP_TEXT, payload)

    close_connection(sock)


def test_asgi_websockets_message_after_fragmented_message():
    client.load('websockets/mirror')

    _, sock, _ = ws.upgrade()

    # Three non-final 300 KiB fragments and a 100 KiB final one: under 1 MiB
    # in total, so this message passed even the old cap.
    payload = '*' * (3 * 300 * 2**10 + 100 * 2**10)

    ws.message(sock, ws.OP_TEXT, payload, fragmention_size=300 * 2**10)

    check_mirror(sock, ws.OP_TEXT, payload)

    # The old per-frame counter was never reset when the final fragment was
    # delivered straight to a waiting receive(), so 900 KiB stayed on it and
    # this 512 KiB frame was charged against 1 MiB - 900 KiB.  That depends on
    # the message above taking the direct-delivery branch, which the mirror
    # application makes near-certain but does not guarantee: if this ever
    # reports a 1009 on an unfixed build, rerun it, do not add a sleep.
    payload = '*' * 512 * 2**10

    ws.frame_write(sock, ws.OP_TEXT, payload)

    check_mirror(sock, ws.OP_TEXT, payload)

    close_connection(sock)


def test_asgi_websockets_frame_over_buffer_limit():
    client.load('websockets/mirror')

    assert 'success' in client.conf(
        {
            'http': {
                'websocket': {
                    'max_frame_size': 16777216,
                    'keepalive_interval': 0,
                }
            }
        },
        'settings',
    ), 'increase max_frame_size'

    _, sock, _ = ws.upgrade()

    # A single frame the configuration allows but which is larger than the
    # module's own 10 MiB accumulation limit.  The floor on that limit is what
    # admits it; this is the only coverage of that branch outside --unsafe.
    payload = '*' * 11 * 2**20

    ws.frame_write(sock, ws.OP_TEXT, payload)

    check_mirror(sock, ws.OP_TEXT, payload)

    close_connection(sock)


def test_asgi_websockets_message_at_buffer_limit():
    client.load('websockets/mirror')

    _, sock, _ = ws.upgrade()

    # A masked frame with an 8-byte length carries 14 bytes of header, so this
    # payload makes a frame of exactly the default 1 MiB max_frame_size.  Ten
    # of them are 10,485,620 bytes, just under the module's 10 MiB.
    f_size = 2**20 - 14
    payload = '*' * (10 * f_size)

    ws.message(sock, ws.OP_TEXT, payload, fragmention_size=f_size)

    check_mirror(sock, ws.OP_TEXT, payload)

    close_connection(sock)


def test_asgi_websockets_message_over_buffer_limit():
    client.load('websockets/mirror')

    _, sock, _ = ws.upgrade()

    # One frame more than the test above: 11,534,182 bytes, over the 10 MiB.
    # A property test, not a regression one -- an unfixed build also answers
    # 1009 here, on the second frame rather than the eleventh.
    f_size = 2**20 - 14
    payload = '*' * (11 * f_size)

    ws.message(sock, ws.OP_TEXT, payload, fragmention_size=f_size)

    check_close(sock, 1009)  # 1009 - CLOSE_TOO_LARGE


def test_asgi_websockets_app_queue_full(wait_for_record):
    gate = f'{option.temp_dir}/stall-gate'
    # The load replaces the settings too.  The default "read_timeout" of
    # 60 s must not close the connection while the application is held.
    client.load(
        'websockets/stall',
        environment={'UNIT_TEST_STALL_GATE': gate},
        settings={
            'http': {
                'websocket': {'read_timeout': 0, 'keepalive_interval': 0}
            }
        },
    )

    _, sock, _ = ws.upgrade()

    # The application blocks on "hold" and reads nothing.  The router puts
    # each frame of the next message in the application port queue, 16384
    # items, so 17000 one-byte frames fill it.  The router must wait for
    # room, not close the connection.  The bytes differ, so a frame out of
    # order shows.  A fixed sleep would not do: sending the frames can take
    # longer than it on a slow CPU, and then the queue never fills.
    ws.frame_write(sock, ws.OP_TEXT, 'hold')

    # Not many more than the queue takes: the rest waits in the socket
    # buffers while the application is held.
    payload = bytes(i % 251 for i in range(17000))

    try:
        assert waitforfiles(gate + '.started', timeout=150), 'application held'
        ws.message(sock, ws.OP_BINARY, payload, fragmention_size=1)

        assert wait_for_record(
            r'websocket: the application queue is full, reading from the '
            r'client paused',
            wait=1500,
        ), 'paused'

    finally:
        Path(gate + '.release').touch()

    frame = ws.message_read(sock, read_timeout=30)

    assert frame['opcode'] == ws.OP_BINARY, 'opcode'
    assert frame['data'] == payload, 'payload'

    close_connection(sock)


def test_asgi_websockets_app_queue_full_timeout(wait_for_record):
    # A fixed 2 s application sleep does not guarantee a full queue for
    # 1 s: sending 20000 fragments can itself take seconds on slower CPUs.
    # Hold the application until the timeout assertion finishes instead.
    gate = f'{option.temp_dir}/stall-gate'
    client.load('websockets/stall', environment={'UNIT_TEST_STALL_GATE': gate})

    try:
        check_app_queue_full_timeout(wait_for_record, gate)
    finally:
        # Release the application, and wait for it without an assert: a
        # failure here must not hide the first one.
        Path(gate + '.release').touch()
        if Path(gate + '.started').exists():
            waitforfiles(gate + '.released', timeout=150)


def check_app_queue_full_timeout(wait_for_record, gate):
    assert 'success' in client.conf(
        {'http': {'websocket': {'read_timeout': 1, 'keepalive_interval': 0}}},
        'settings',
    ), 'read_timeout'

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'stall')
    try:
        assert waitforfiles(gate + '.started', timeout=150), 'application stalled'
        ws.message(sock, ws.OP_BINARY, b'*' * 20000, fragmention_size=1)

        assert wait_for_record(
            r'websocket: the application read nothing for 1000 ms, closing'
        ), 'closed'

        # The router closes the connection.  A reset is also a close: the
        # client frames the router did not read are still in its socket.  An
        # open socket raises a timeout here.
        sock.settimeout(5)

        try:
            assert sock.recv(1) == b'', 'connection closed'

        except ConnectionResetError:
            pass

    finally:
        sock.close()


SHM_ALERT = (
    r'websocket: no shared memory buffer for \d+ bytes of a \d+ byte frame, '
    r'closing the connection'
)


@contextmanager
def shm_segment_failure(skip_alert, text):
    # The router copies each client frame into the application's outgoing
    # shared memory.  A frame over 15 bytes goes to the application by
    # reference and holds its 16 KiB chunk until the application reads it,
    # so with the application stalled, 2000 frames of 64 bytes want more
    # chunks than the 640 of one 10 MiB segment.  The pool has no limit but
    # the segments the router can create: with RLIMIT_NOFILE at the router's
    # open descriptor count, memfd_create() fails and the frame has nowhere
    # to go.  The application is held until the assertions are done: a
    # resumed application frees chunks, and then nothing fails.
    skip_alert(
        r'(memfd_create|shm_open)\(.+\) failed',
        r'websocket: no shared memory buffer',
    )

    gate = f'{option.temp_dir}/stall-gate'
    client.load('websockets/stall', environment={'UNIT_TEST_STALL_GATE': gate})

    router = pid_by_name('unit: router')
    assert router is not None, 'router pid'
    router = int(router)

    # prlimit() on another process needs the same user or CAP_SYS_RESOURCE,
    # and a container's seccomp profile can refuse it (Alpine on armv7).
    try:
        limits = resource.prlimit(router, resource.RLIMIT_NOFILE)

    except PermissionError:
        pytest.skip('prlimit() on the router is not permitted here')

    _, sock, _ = ws.upgrade()

    try:
        ws.frame_write(sock, ws.OP_TEXT, text)
        assert waitforfiles(gate + '.started', timeout=150), 'application stalled'

        # The soft limit only: raising the hard limit of another process
        # back needs CAP_SYS_RESOURCE, which a container may not have.
        nfds = len(os.listdir(f'/proc/{router}/fd'))
        resource.prlimit(router, resource.RLIMIT_NOFILE, (nfds, limits[1]))

        # The send stops on the close; see frame_write().
        ws.message(sock, ws.OP_BINARY, b'*' * (2000 * 64), fragmention_size=64)

        yield sock

    finally:
        resource.prlimit(router, resource.RLIMIT_NOFILE, limits)

        Path(gate + '.release').touch()
        if Path(gate + '.started').exists():
            waitforfiles(gate + '.released', timeout=150)

        sock.close()


@pytest.mark.skipif(
    not hasattr(resource, 'prlimit'),
    reason='lowers the router RLIMIT_NOFILE with prlimit()',
)
def test_asgi_websockets_shm_segment_failure_close(
    findall, skip_alert, wait_for_record
):
    # The router must send the client a CLOSE frame with code 1011 before it
    # closes the connection, and alert once, not once per frame (#658).
    with shm_segment_failure(skip_alert, 'stall') as sock:
        try:
            frame = ws.frame_read(sock)

        except ConnectionResetError:
            pytest.fail('The server reset the connection, no CLOSE frame.')

        check_close(sock, 1011, frame=frame)  # 1011 - INTERNAL_SERVER_ERROR

        assert wait_for_record(SHM_ALERT), 'alert'
        assert len(findall(SHM_ALERT)) == 1, 'one alert per connection'


@pytest.mark.skipif(
    not hasattr(resource, 'prlimit'),
    reason='lowers the router RLIMIT_NOFILE with prlimit()',
)
def test_asgi_websockets_shm_segment_failure_after_app_close(
    skip_alert, wait_for_record
):
    # The same failure after the application sent its CLOSE frame and kept
    # the request open: ASGI sends "websocket.close" as a frame and ends the
    # request only when the coroutine returns, for example after
    # "websocket.disconnect".  No frame may follow a CLOSE (RFC 6455 Section
    # 5.5.1), so the router must close the connection without a CLOSE frame
    # of its own: the client reads the application's one and then the end
    # of the connection.
    with shm_segment_failure(skip_alert, 'close-stall') as sock:
        try:
            frame = ws.frame_read(sock)

        except ConnectionResetError:
            pytest.fail('The server reset the connection, no CLOSE frame.')

        check_close(sock, 1000, no_close=True, frame=frame)  # the app's

        assert wait_for_record(SHM_ALERT), 'alert'

        # Then the end of the connection: an EOF, or a reset when the router
        # still had unread frames.  A second CLOSE frame would read as b'\x88'.
        assert select.select([sock], [], [], 60)[0], 'connection closed'

        try:
            data = sock.recv(1)

        except ConnectionResetError:
            data = b''

        assert data == b'', 'no frame after the application CLOSE'


def test_asgi_websockets_second_frame_over_buffer_limit():
    client.load('websockets/mirror')

    assert 'success' in client.conf(
        {
            'http': {
                'websocket': {
                    'max_frame_size': 33554432,
                    'keepalive_interval': 0,
                }
            }
        },
        'settings',
    ), 'increase max_frame_size'

    _, sock, _ = ws.upgrade()

    # The floor admits one over-limit frame into an empty queue and no more,
    # so the connection holds at most one.  Non-final, so it is suspended
    # whatever the application is doing.  Also a property test: an unfixed
    # build refuses the 12 MiB frame itself.
    ws.frame_write(sock, ws.OP_TEXT, '*' * 12 * 2**20, fin=False)

    # Without this pause the CONT frame can reach the application before the
    # 12 MiB frame has been processed; on CI that failed with "Invalid state:
    # attempt to process CONT frame".
    time.sleep(2)

    ws.frame_write(sock, ws.OP_CONT, '*', fin=True)

    check_close(sock, 1009)  # 1009 - CLOSE_TOO_LARGE


@pytest.mark.parametrize('delay', ['0', '1'])
def test_asgi_websockets_close_between_fragments(wait_for_record, delay):
    client.load('websockets/slow_receive')

    _, sock, _ = ws.upgrade(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Version': 13,
            'X-Delay': delay,
        }
    )

    # A client can close the connection before the last fragment.  The
    # application gets the whole message before it and then the disconnect,
    # not a message made of the fragment and the data of CLOSE.
    ws.frame_write(sock, ws.OP_TEXT, 'whole')
    ws.frame_write(sock, ws.OP_TEXT, 'part', fin=False)
    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())

    assert (
        wait_for_record(
            r"events: \['websocket.receive', \"'whole'\", "
            r"'websocket.disconnect'\] 1000"
        )
        is not None
    ), 'message, then disconnect'

    sock.close()


def test_asgi_websockets_close_after_frame_over_buffer_limit():
    client.load('websockets/mirror')

    assert 'success' in client.conf(
        {
            'http': {
                'websocket': {
                    'max_frame_size': 33554432,
                    'keepalive_interval': 0,
                }
            }
        },
        'settings',
    ), 'increase max_frame_size'

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, '*' * 12 * 2**20, fin=False)

    # The same pause as above: let the 12 MiB frame be processed first.
    time.sleep(2)

    # CLOSE is exempt from the accumulation limit: it is at most 125 bytes and
    # refusing it would replace the disconnect the application is owed with a
    # 1009.  Drop the exemption and this returns 1009 instead of 1000.
    ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())

    check_close(sock)


# settings


def test_asgi_websockets_handshake_body():
    client.load('websockets/mirror')

    # More than "body_buffer_size": the body comes after the request starts.
    body = 'a' * 256 * 1024

    sock = client.get(
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Version': 13,
            'Content-Length': len(body),
        },
        no_recv=True,
    )
    time.sleep(0.2)
    sock.sendall(body.encode())

    resp = b''
    while b'\r\n\r\n' not in resp:
        data = sock.recv(4096)
        assert data, 'connection closed'
        resp += data

    assert resp.startswith(b'HTTP/1.1 101'), 'handshake'

    ws.frame_write(sock, ws.OP_TEXT, 'blah')
    assert ws.frame_read(sock)['data'].decode() == 'blah', 'mirror'

    sock.close()


def test_asgi_websockets_max_frame_size():
    client.load('websockets/mirror')

    assert 'success' in client.conf(
        {'http': {'websocket': {'max_frame_size': 100}}}, 'settings'
    ), 'configure max_frame_size'

    _, sock, _ = ws.upgrade()

    payload = '*' * 94
    opcode = ws.OP_TEXT

    ws.frame_write(sock, opcode, payload)  # frame length is 100

    frame = ws.frame_read(sock)
    check_frame(frame, True, opcode, payload)

    payload = '*' * 95

    ws.frame_write(sock, opcode, payload)  # frame length is 101
    check_close(sock, 1009)  # 1009 - CLOSE_TOO_LARGE


def test_asgi_websockets_read_timeout():
    client.load('websockets/mirror')

    assert 'success' in client.conf(
        {'http': {'websocket': {'read_timeout': 5}}}, 'settings'
    ), 'configure read_timeout'

    _, sock, _ = ws.upgrade()

    frame = ws.frame_to_send(ws.OP_TEXT, 'blah')
    sock.sendall(frame[:2])

    time.sleep(2)

    check_close(sock, 1001)  # 1001 - CLOSE_GOING_AWAY


def test_asgi_websockets_keepalive_interval():
    client.load('websockets/mirror')

    assert 'success' in client.conf(
        {'http': {'websocket': {'keepalive_interval': 5}}}, 'settings'
    ), 'configure keepalive_interval'

    _, sock, _ = ws.upgrade()

    frame = ws.frame_to_send(ws.OP_TEXT, 'blah')
    sock.sendall(frame[:2])

    time.sleep(2)

    frame = ws.frame_read(sock)
    check_frame(frame, True, ws.OP_PING, '')  # PING frame

    sock.close()


def test_asgi_websockets_client_locks_app():
    client.load('websockets/mirror')

    message = 'blah'

    _, sock, _ = ws.upgrade()

    assert 'success' in client.conf({}), 'remove app'

    ws.frame_write(sock, ws.OP_TEXT, message)

    frame = ws.frame_read(sock)

    assert message == frame['data'].decode('utf-8'), 'client'

    sock.close()


def test_asgi_websockets_send_surrogate():
    client.load('websockets/json')

    _, sock, _ = ws.upgrade()
    _, sock2, _ = ws.upgrade()

    # A valid JSON string that Python cannot encode to UTF-8.

    ws.frame_write(sock2, ws.OP_TEXT, '"\\ud800"')

    # The send() raises an exception, and only this connection is closed.

    check_close(sock2, 1011)

    ws.frame_write(sock, ws.OP_TEXT, '"blah"')
    check_frame(ws.frame_read(sock), True, ws.OP_TEXT, 'blah')

    close_connection(sock)
