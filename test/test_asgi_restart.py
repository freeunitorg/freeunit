"""An application restart lets the old process finish its requests."""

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


def restart(name):
    assert 'success' in client.conf_get(
        f'/control/applications/{name}/restart'
    )


def request(delay, **kwargs):
    return client.get(
        headers={
            'Host': 'localhost',
            'X-Delay': str(delay),
            'Connection': 'close',
        },
        **kwargs,
    )


def response(sock):
    resp = client.recvall(sock).decode()
    sock.close()

    return client._resp_to_dict(resp)


@pytest.mark.slow
def test_asgi_restart_request_in_flight():
    client.load('delayed', processes=2)

    old = request(6, no_recv=True)
    time.sleep(1)

    restart('delayed')

    # A new process serves while the old one still has its request.
    start = time.time()
    assert request(0)['status'] == 200, 'new process'
    assert time.time() - start < 4, 'did not wait for the old process'

    assert response(old)['status'] == 200, 'request in flight'


def test_asgi_restart_websocket():
    """A WebSocket connection does not keep the old process."""

    client.load('restart_websocket', processes=1)

    _, sock, _ = ws.upgrade()

    ws.frame_write(sock, ws.OP_TEXT, 'before restart')
    assert ws.frame_read(sock)['data'].decode() == 'before restart'

    restart('restart_websocket')

    # With one process, this waits until the old one has exited.
    assert request(0, read_timeout=10)['status'] == 200, 'new process'

    sock.settimeout(10)

    while sock.recv(4096):
        pass

    sock.close()


def test_asgi_restart_websocket_handshake():
    """Nor does one whose handshake is unanswered at the restart."""

    client.load('restart_websocket', processes=1)

    sock = client.get(
        url='/slow',
        headers={
            'Host': 'localhost',
            'Upgrade': 'websocket',
            'Connection': 'Upgrade',
            'Sec-WebSocket-Key': ws.key(),
            'Sec-WebSocket-Version': 13,
        },
        no_recv=True,
    )
    time.sleep(1)

    restart('restart_websocket')

    assert request(0, read_timeout=10)['status'] == 200, 'new process'

    # The connection is closed, with or without the 101 before it.
    sock.settimeout(10)

    while sock.recv(4096):
        pass

    sock.close()
