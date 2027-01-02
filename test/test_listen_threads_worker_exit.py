"""A worker crash after a "listen_threads" decrease.

A router thread that the decrease removes still serves the requests that it
has.  It was not told when an application process ended, so a request that this
process had taken got no answer, and the thread and the old configuration
stayed for ever.
"""

import os
import signal
import socket
import time
from pathlib import Path

import pytest
from conftest import pid_by_name

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

REQUESTS = 6


@pytest.fixture(autouse=True)
def setup_method_fixture():
    yield

    # The no-restart suite preserves /settings between tests.
    client.conf_delete('settings/listen_threads')


def _workers():
    pid = pid_by_name('unit: "threads" prototype')
    path = Path(f'/proc/{pid}/task/{pid}/children')

    if not path.exists():
        pytest.skip('no list of child processes in /proc')

    return [int(p) for p in path.read_text(encoding='utf-8').split()]


def _all_busy():
    procs = client.conf_get('/status/applications/threads/processes')

    return procs['running'] == REQUESTS and procs['idle'] == 0


@pytest.mark.parametrize('threads', [4, 1])
def test_listen_threads_worker_exit(skip_alert, threads):
    skip_alert(r'process \d+ exited on signal 9', r'last message send failed')

    client.load('threads', processes=REQUESTS)

    assert 'success' in client.conf({'listen_threads': 4}, 'settings')

    # The connections go to different router threads.
    socks = [
        client.get(
            headers={'Host': 'localhost', 'X-Delay': '60'}, no_recv=True
        )
        for _ in range(REQUESTS)
    ]

    # Each process has taken one request.
    for _ in range(100):
        if _all_busy():
            break

        time.sleep(0.1)

    assert _all_busy()

    assert 'success' in client.conf(str(threads), 'settings/listen_threads')

    workers = _workers()
    assert len(workers) == REQUESTS

    for pid in workers:
        os.kill(pid, signal.SIGKILL)

    for i, sock in enumerate(socks):
        sock.settimeout(5)

        try:
            data = sock.recv(4096)

        except socket.timeout:
            data = b''

        sock.close()

        assert data.startswith(b'HTTP/1.1 503 '), f'request {i}'
