"""A router that does not run for some seconds must not end a response.

A small part of a response goes to the router through the port queue.  When
the shared memory of the application is at its limit, a larger part goes to
the socket, and the application first waits until the router has taken the
small part.
"""

import os
import signal
import time
from pathlib import Path

from packaging import version

from conftest import pid_by_name
from unit.applications.lang.python import ApplicationPython
from unit.utils import waitforfiles

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.5')}
}

client = ApplicationPython(load_module='asgi')


def test_asgi_send_stall_router_stopped(temp_dir):
    client.load('send_stall', processes=1, limits={'shm': 1})

    # Shared memory works, so the parts can use the port queue.
    assert client.get()['status'] == 200

    steps = f'{temp_dir}/steps'
    os.mkdir(steps)
    os.chmod(steps, 0o777)

    def request(role):
        return client.get(
            headers={
                'Host': 'localhost',
                'X-Role': role,
                'X-Steps': steps,
                'Connection': 'close',
            },
            no_recv=True,
        )

    parts = request('parts')
    fill = request('fill')

    # The application has both requests before the router stops.
    time.sleep(1)

    router = int(pid_by_name('unit: router'))
    os.kill(router, signal.SIGSTOP)

    try:
        Path(f'{steps}/small').touch()
        assert waitforfiles(f'{steps}/small.sent'), 'small part sent'

        Path(f'{steps}/fill').touch()
        time.sleep(1)

        Path(f'{steps}/large').touch()
        time.sleep(3)

    finally:
        os.kill(router, signal.SIGCONT)

    resp = client.recvall(parts, read_timeout=10)
    parts.close()

    assert resp.startswith(b'HTTP/1.1 200 '), 'status'
    assert b's' * 10 in resp, 'small part'
    assert b'l' * 700 in resp, 'large part'
    assert resp.endswith(b'0\r\n\r\n'), 'complete'

    size = len(client.recvall(fill, read_timeout=10, buff_size=1 << 20))
    fill.close()

    assert size > 12 * 1024 * 1024, 'the other response'
