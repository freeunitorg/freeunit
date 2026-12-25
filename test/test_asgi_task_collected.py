# Copyright (C) FreeUnit contributors.

import pytest
from packaging import version

from unit.applications.lang.python import ApplicationPython
from unit.applications.websockets import ApplicationWebsocket

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.7')}
}

client = ApplicationPython(load_module='asgi')
ws = ApplicationWebsocket()


@pytest.fixture(autouse=True)
def setup_method_fixture():
    # The debug allocator fills freed memory, so a late use of it is seen.
    client.load(
        'websockets/task_collected',
        environment={'PYTHONMALLOC': 'malloc_debug'},
    )


@pytest.mark.parametrize('event', ['none', 'frame', 'close', 'disconnect'])
def test_asgi_task_collected_websocket(event, wait_for_record):
    """
    asyncio keeps only weak references to tasks.  A task that waits for a
    future of its own must live as long as its request.
    """

    resp, sock, _ = ws.upgrade()
    assert resp['status'] == 101, 'upgrade'
    assert wait_for_record(r'websocket task waits') is not None

    assert client.get(url='/collect')['status'] == 200, 'collect'

    if event == 'frame':
        ws.frame_write(sock, ws.OP_TEXT, 'message')

    elif event == 'close':
        ws.frame_write(sock, ws.OP_CLOSE, ws.serialize_close())

    elif event == 'disconnect':
        sock.close()

    assert client.get(url='/collect')['status'] == 200, 'worker answers'
    assert client.get(url='/wake')['status'] == 200, 'wake'
    assert (
        wait_for_record(r'websocket task woke up', wait=30) is not None
    ), 'task is kept'

    sock.close()


def test_asgi_task_collected_http(wait_for_record):
    sock = client.get(no_recv=True)
    assert wait_for_record(r'http task waits') is not None

    assert client.get(url='/collect')['status'] == 200, 'collect'
    assert client.get(url='/wake')['status'] == 200, 'wake'

    assert (
        wait_for_record(r'http task woke up', wait=30) is not None
    ), 'task is kept'
    assert client.recvall(sock).startswith(b'HTTP/1.1 200'), 'response'

    sock.close()


def test_asgi_task_collected_lifespan(wait_for_record):
    assert 'success' in client.conf(
        '"lifespan"',
        'applications/websockets%2Ftask_collected/callable',
    )

    assert client.get(url='/collect')['status'] == 200, 'collect'
    assert client.get(url='/wake')['status'] == 200, 'wake'

    assert (
        wait_for_record(r'lifespan task woke up', wait=30) is not None
    ), 'task is kept'
