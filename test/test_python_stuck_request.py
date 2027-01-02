"""A process that still runs a timed out request must not count as free.

"limits": {"timeout"} answers the request with 503, but its process still
runs the script.  With "spare" 0 and "max" not reached the router has to
start another process for the next request.
"""

import threading
import time

import pytest

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

TIMEOUT = 3
HOLD = 12


def _load(processes, **kwargs):
    client.load(
        'threads',
        processes={'spare': 0, 'idle_timeout': 5, **processes},
        limits={'timeout': TIMEOUT},
        **kwargs,
    )

    # Start the first process, so that the deadline covers the request only.
    assert _get()[0] == 200, 'first process'


def _processes():
    return client.conf_get('/status/applications/threads/processes')


def _get(delay=0):
    start = time.time()

    resp = client.get(
        headers={
            'Host': 'localhost',
            'X-Delay': str(delay),
            'Connection': 'close',
        },
        read_timeout=HOLD,
    )

    return resp['status'], time.time() - start


def test_python_stuck_request_starts_process():
    # "max" 3, so that one process too many would show.
    _load({'max': 3})

    assert _get(HOLD)[0] == 503, 'the long request meets its deadline'

    procs = _processes()
    assert procs['running'] == 1, f'one process so far: {procs}'
    assert procs['detached'] == 1, f'the script still runs: {procs}'

    for _ in range(3):
        status, elapsed = _get()

        assert status == 200, f'the stuck process blocks others: {_processes()}'
        assert elapsed < TIMEOUT, f'the request waited {elapsed:.1f}s'

    procs = _processes()
    assert procs['running'] == 2, f'one more process: {procs}'
    assert procs['starting'] == 0, f'and no more than one: {procs}'


@pytest.mark.slow
def test_python_stuck_request_no_start_without_requests():
    _load({'max': 3})

    assert _get(HOLD)[0] == 503
    assert _get()[0] == 200

    # The second process goes idle and is stopped.  Nobody waits, so no other
    # process may start in its place.
    deadline = time.time() + 5 + 3
    while time.time() < deadline and _processes()['running'] != 1:
        time.sleep(0.1)

    procs = _processes()
    assert procs['running'] == 1, f'the idle process was stopped: {procs}'

    time.sleep(1)

    procs = _processes()
    assert procs['running'] + procs['starting'] == 1, f'no request: {procs}'


@pytest.mark.slow
def test_python_stuck_request_max():
    _load({'max': 1})

    assert _get(HOLD)[0] == 503

    status, elapsed = _get()

    assert status == 503, '"max" still bounds the processes'
    assert elapsed >= TIMEOUT - 0.5
    assert _processes()['running'] == 1


def _wait_both_threads():
    # The second thread registers on its own time.  Until it does, two
    # requests at once start a second process, which the idle timer stops.
    def get(idents):
        resp = client.get(
            headers={'Host': 'localhost', 'X-Delay': '1', 'Connection': 'close'}
        )
        idents.add(resp['headers']['X-Thread'])

    for _ in range(5):
        idents = set()
        pair = [threading.Thread(target=get, args=(idents,)) for _ in range(2)]

        for thread in pair:
            thread.start()

        for thread in pair:
            thread.join()

        procs = _processes()

        if len(idents) == 2 and procs['running'] + procs['starting'] == 1:
            return

        deadline = time.time() + 10
        while time.time() < deadline and _processes()['running'] > 1:
            time.sleep(0.1)

        # With "spare" 0 the idle timer can stop both.
        if _processes()['running'] == 0:
            assert _get()[0] == 200, 'a process again'

    pytest.fail(f'no process with two threads: {procs}')


def test_python_stuck_request_all_threads():
    _load({'max': 2}, threads=2)
    _wait_both_threads()

    # Both threads of the first process take a request that is too long.
    status = []
    stuck = [
        threading.Thread(target=lambda: status.append(_get(HOLD)[0]))
        for _ in range(2)
    ]

    for thread in stuck:
        thread.start()

    for thread in stuck:
        thread.join()

    assert status == [503, 503], 'the long requests meet their deadline'

    procs = _processes()
    assert procs['running'] + procs['starting'] == 1, f'one process: {procs}'

    status, elapsed = _get()

    assert status == 200, f'no thread is free: {_processes()}'
    assert elapsed < TIMEOUT, f'the request waited {elapsed:.1f}s'
