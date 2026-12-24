import os
import signal
import socket
import time
from pathlib import Path

import pytest

from conftest import pid_by_name
from unit.control import Control
from unit.option import option

client = Control()

if option.system != 'Linux':
    pytest.skip('the queue length is of Linux', allow_module_level=True)


def configure(addr, backlog):
    listener = {"pass": "routes"}

    if backlog is not None:
        listener['backlog'] = backlog

    assert 'success' in client.conf(
        {
            "listeners": {f'unix:{addr}': listener},
            "routes": [{"action": {"return": 200}}],
            "applications": {},
        }
    )


def stopped(pid):
    """All threads of the process are stopped."""

    return all(
        stat.read_text(encoding='utf-8').rsplit(') ', 1)[1][0] == 'T'
        for stat in Path(f'/proc/{pid}/task').glob('*/stat')
    )


def queue_length(addr, limit=20):
    """Counts the connections that a listener takes when nothing accepts
    them: Linux puts one more than the backlog in the queue."""

    router = int(pid_by_name('unit: router'))
    socks = []

    os.kill(router, signal.SIGSTOP)

    try:
        while not stopped(router):
            time.sleep(0.01)

        while len(socks) < limit:
            sock = socket.socket(socket.AF_UNIX)
            socks.append(sock)
            sock.setblocking(False)

            try:
                sock.connect(addr)

            except BlockingIOError:
                return len(socks) - 1

        return limit

    finally:
        for sock in socks:
            sock.close()

        os.kill(router, signal.SIGCONT)


def test_listener_backlog_update(temp_dir):
    addr = f'{temp_dir}/listener.sock'

    configure(addr, 2)
    assert queue_length(addr) == 3, 'new listener'

    configure(addr, 5)
    assert queue_length(addr) == 6, 'more'

    configure(addr, 1)
    assert queue_length(addr) == 2, 'less'

    configure(addr, None)
    assert queue_length(addr) == 20, 'default'

    assert client.get(sock_type='unix', addr=addr)['status'] == 200
