"""A request that the router gives up on must not free the worker (#996).

The worker keeps running the request after the client closed the
connection, or after the router refused the response.  Until it sends its
last message, the router must count its process busy: not idle, and not
reapable by idle_timeout.  After the last message the process is idle
again.
"""

import os
import time
from pathlib import Path

from unit.applications.lang.python import ApplicationPython
from unit.utils import waitforfiles

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

IDLE_TIMEOUT = 1


def app_processes():
    return client.conf_get('/status/applications/stream_abandon/processes')


def abandon(temp_dir, status, headers=None, processes=None):
    """Start a request that streams until the stop file exists, read the
    start of the response, and close the connection."""

    if processes is None:
        processes = {'max': 1, 'spare': 0, 'idle_timeout': IDLE_TIMEOUT}

    client.load('stream_abandon', processes=processes)

    marker = f'{temp_dir}/done'
    stop = f'{temp_dir}/stop'

    sock = client.get(
        headers={
            'Host': 'localhost',
            'X-Duration': '60',
            'X-Marker': marker,
            'X-Stop': stop,
            'Connection': 'close',
            **(headers or {}),
        },
        no_recv=True,
    )
    assert sock.recv(4096).startswith(
        f'HTTP/1.1 {status}'.encode()
    ), 'response started'
    sock.close()

    return marker, stop


def check_busy_then_idle(marker, stop):
    # Sample past idle_timeout.  The worker streams until the stop file
    # exists, so each sample is taken while it runs the request.
    samples = []
    deadline = time.monotonic() + IDLE_TIMEOUT + 1
    while time.monotonic() < deadline:
        samples.append(app_processes())
        time.sleep(0.25)

    still_runs = not os.path.exists(marker)

    # Let the worker finish, also when an assertion below ends the test.
    Path(stop).touch()

    assert still_runs, 'the worker ran the request during the samples'

    idle = [s['idle'] for s in samples]
    running = [s['running'] for s in samples]

    assert max(idle) == 0, f'busy worker counted idle: {idle}'
    assert min(running) == 1, f'busy worker stopped: {running}'

    # The last message of the worker gives the process back: it is idle
    # again, and idle_timeout stops it.
    assert waitforfiles(marker, timeout=100), 'the worker finished'

    for _ in range(100):
        if app_processes()['running'] == 0:
            break

        time.sleep(0.1)

    assert app_processes()['running'] == 0, 'idle_timeout stopped the worker'

    assert client.get()['status'] == 200, 'next request'


def test_python_stream_abandon_keeps_worker_busy(temp_dir):
    # The client closes the connection in the middle of the response.
    marker, stop = abandon(temp_dir, 200)

    check_busy_then_idle(marker, stop)


def test_python_stream_abandon_refused_response(temp_dir):
    # The router refuses the response: no coding is acceptable, so the
    # answer is 406.  The worker does not know and streams on.
    marker, stop = abandon(
        temp_dir, 406, headers={'Accept-Encoding': 'identity;q=0'}
    )

    check_busy_then_idle(marker, stop)
