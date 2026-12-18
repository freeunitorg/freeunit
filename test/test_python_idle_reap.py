"""The idle timer stops a process while requests reach it (#1102, #1103).

The application has one process, "spare" 0 and "idle_timeout" 1.  The test
stops the process with SIGSTOP, so the QUIT of the idle timer waits in its
port until SIGCONT.  Thus the windows of the issues are open for as long as
the test needs:

- a request that waits in the shared queue when the process exits must be
  served by a new process (#1102);
- the other contexts of a process that the timer stopped must not make the
  process idle again, so the timer does not stop it a second time and
  "processes" does not wrap (#1103);
- a request that arrives while such a process exits must wait for it, and
  not be answered 503 at once (#1103).
"""

import os
import signal
import subprocess
import threading
import time

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

NAME = 'idle_reap'
READ_TIMEOUT = 10


def _app_pids():
    out = subprocess.check_output(
        ['ps', '-ax', '-o', 'pid', '-o', 'command']
    ).decode()

    return {
        int(line.split()[0])
        for line in out.splitlines()
        if f'unit: "{NAME}" application' in line
    }


def _wait(predicate, timeout=10):
    deadline = time.time() + timeout

    while time.time() < deadline:
        value = predicate()

        if value:
            return value

        time.sleep(0.05)

    return None


def _status():
    return client.conf_get(f'/status/applications/{NAME}')


def _load(threads):
    client.load(
        'threads',
        name=NAME,
        threads=threads,
        processes={"max": 1, "spare": 0, "idle_timeout": 1},
    )


def _start_one():
    assert client.get()['status'] == 200

    pids = _wait(_app_pids)
    assert pids is not None and len(pids) == 1, f'processes: {pids}'

    return pids.pop()


def _request(results):
    try:
        resp = client.get(
            headers={'Host': 'localhost', 'Connection': 'close'},
            read_timeout=READ_TIMEOUT,
        )
        results.append(resp['status'])

    except BaseException as exc:  # noqa: BLE001
        results.append(repr(exc))


def _start_request():
    results = []
    thread = threading.Thread(target=_request, args=(results,))
    thread.start()

    return thread, results


def _wait_stopped():
    """Wait until the idle timer has taken the process out of the idle
    queue and sent its QUIT."""

    assert _wait(lambda: _status()['processes']['idle'] == 0, 5), (
        f'the idle timer did not run: {_status()}'
    )


def _join(thread, results):
    thread.join(READ_TIMEOUT + 5)

    assert not thread.is_alive(), 'the request hung'
    assert results == [200], f'the request was answered {results}'


def test_python_idle_reap_queued_request():
    """A request reaches the shared queue after the idle timer sent its
    QUIT, and waits there when the process reads the QUIT and exits.  A new
    process must serve it."""

    _load(1)

    pid = _start_one()

    os.kill(pid, signal.SIGSTOP)

    try:
        # The idle timer keeps a process while a request waits for one, so
        # the request goes into the queue after the QUIT.
        _wait_stopped()

        thread, results = _start_request()

        time.sleep(0.5)

    finally:
        os.kill(pid, signal.SIGCONT)

    _join(thread, results)


def test_python_idle_reap_other_context():
    """Another context of the stopped process takes a request and answers
    it.  The timer must not stop the process a second time."""

    _load(4)

    pid = _start_one()

    os.kill(pid, signal.SIGSTOP)

    try:
        # The idle timer keeps a process while a request waits for one, so
        # the request goes into the queue after the QUIT.
        _wait_stopped()

        thread, results = _start_request()

        time.sleep(0.5)

    finally:
        os.kill(pid, signal.SIGCONT)

    _join(thread, results)

    assert _wait(lambda: pid not in _app_pids()), 'the process did not exit'

    # Give the idle timer time to run again.
    time.sleep(2)

    running = _status()['processes']['running']
    assert running in (0, 1), f'running processes: {running}'

    thread, results = _start_request()
    _join(thread, results)

    assert 'success' in client.conf({"listeners": {}, "applications": {}})


def test_python_idle_reap_no_503():
    """A request that arrives after the timer stopped a process of four
    contexts must wait for the process to exit, not be answered 503."""

    _load(4)

    pid = _start_one()

    os.kill(pid, signal.SIGSTOP)

    try:
        _wait_stopped()

        thread, results = _start_request()

        time.sleep(0.5)

        assert results == [], f'the request was answered at once: {results}'

        running = _status()['processes']['running']
        assert running == 1, f'running processes: {running}'

    finally:
        os.kill(pid, signal.SIGCONT)

    _join(thread, results)
