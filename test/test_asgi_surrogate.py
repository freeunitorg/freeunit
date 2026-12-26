"""ASGI messages with a string that has no UTF-8 form.

A Python string can hold a lone surrogate, and such a string cannot be
encoded in UTF-8.  send() must raise the UnicodeEncodeError that Python made
for it, and the application must work after that.
"""

from packaging import version

from unit.applications.lang.python import ApplicationPython
from unit.applications.websockets import ApplicationWebsocket

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.5')}
}

client = ApplicationPython(load_module='asgi')
ws = ApplicationWebsocket()


def test_asgi_surrogate_type():
    client.load('surrogate')

    resp = client.get()

    assert resp['status'] == 200
    assert resp['body'] == 'UnicodeEncodeError UnicodeEncodeError', (
        'lifespan and http'
    )


def test_asgi_surrogate_websocket_type():
    client.load('surrogate')

    resp, sock, _ = ws.upgrade()
    assert resp['status'] == 101, 'upgrade'

    ws.frame_write(sock, ws.OP_TEXT, '')

    frame = ws.frame_read(sock)
    assert frame['opcode'] == ws.OP_TEXT, 'opcode'
    assert frame['data'] == b'UnicodeEncodeError', 'exception'

    assert ws.frame_read(sock)['opcode'] == ws.OP_CLOSE, 'close'

    sock.close()


def test_asgi_surrogate_startup_failed(findall, wait_for_record):
    client.load('surrogate', callable='startup_failed')

    assert client.get()['status'] == 503

    assert (
        wait_for_record(r'\[error\].*Application startup failed') is not None
    ), 'error message'
    assert (
        wait_for_record(r'UnicodeEncodeError.+surrogates not allowed')
        is not None
    ), 'message exception'

    # send() did not return with this exception set.
    assert not findall(r'SystemError'), 'send'
