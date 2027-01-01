"""An upgrade that comes before the acknowledgement of the request.

libunit acknowledges a request before the application gets it, so the
language modules cannot send this.  With the argument "early",
build/unit_websocket_echo (src/test/nxt_unit_websocket_echo.c) sends a 101
response in place of its first acknowledgement.
"""

from pathlib import Path

import pytest

from unit.applications.websockets import ApplicationWebsocket
from unit.option import option

client = ApplicationWebsocket()


def _executable():
    return f'{option.current_dir}/build/unit_websocket_echo'


@pytest.fixture(autouse=True)
def setup_method_fixture():
    if not Path(_executable()).is_file():
        pytest.skip('build/unit_websocket_echo not built (configure --tests)')


def test_external_websocket_early_upgrade(skip_alert, findall):
    alert = r'sent an upgrade before the acknowledgement of the request'
    skip_alert(alert)

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/echo"}},
            "applications": {
                "echo": {
                    "type": "external",
                    "processes": 1,
                    "working_directory": option.temp_dir,
                    "executable": _executable(),
                    "arguments": ["early"],
                }
            },
        }
    )

    # The client gets the whole error response and can use the connection.
    resp, sock, _ = client.upgrade()

    assert resp['status'] == 503, 'early upgrade'

    body = resp['body']
    length = int(resp['headers']['Content-Length'])

    while len(body) < length:
        chunk = sock.recv(4096).decode()
        assert chunk, 'whole body'
        body += chunk

    assert len(body) == length, 'body length'

    assert len(findall(alert)) == 1

    # The next upgrade comes after the acknowledgement.
    resp, sock, _ = client.upgrade(sock=sock)

    assert resp['status'] == 101, 'upgrade'

    client.frame_write(sock, client.OP_TEXT, 'echo')

    assert client.frame_read(sock)['data'].decode() == 'echo'

    client.frame_write(sock, client.OP_CLOSE, client.serialize_close())

    assert client.frame_read(sock)['opcode'] == client.OP_CLOSE

    sock.close()
