"""A process that does not exit after a QUIT is killed ("quit_timeout").

The prototype keeps the time, so it does not matter who sent the QUIT: the
idle timer (test_python_idle_reap.py), a restart of the application, or a new
configuration without it.
"""

import os
import signal
import subprocess
import threading
import time

import pytest

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

NAME = 'quit_timeout'


def _pids(kind='application'):
    out = subprocess.check_output(
        ['ps', '-ax', '-o', 'pid', '-o', 'command']
    ).decode()

    return {
        int(line.split()[0])
        for line in out.splitlines()
        if f'unit: "{NAME}" {kind}' in line
    }


def _wait(predicate, timeout=10):
    deadline = time.time() + timeout

    while time.time() < deadline:
        if predicate():
            return True

        time.sleep(0.05)

    return False


def _load(script='idle_stuck', quit_timeout=2, **kwargs):
    client.load(
        script, name=NAME, limits={"quit_timeout": quit_timeout}, **kwargs
    )


def _restart():
    assert 'success' in client.conf_get(f'/control/applications/{NAME}/restart')


def _stick():
    """Make the process one that never exits by itself."""

    assert client.get(url='/?stuck')['status'] == 200

    pids = _pids()
    assert len(pids) == 1

    return pids.pop()


@pytest.fixture(autouse=True)
def kill_left(skip_alert):
    skip_alert(r'exited on signal 9')

    yield

    for pid in _pids():
        os.kill(pid, signal.SIGKILL)


@pytest.mark.parametrize('pid_ns', [False, True])
def test_python_quit_timeout_restart(pid_ns, require, wait_for_record):
    """With "max" 1 the new process starts once the old one is gone."""

    isolation = {}

    if pid_ns:
        require({'features': {'isolation': ['pid']}, 'privileged_user': True})
        isolation = {'namespaces': {'pid': True}}

    _load(isolation=isolation)

    stuck = _stick()
    prototypes = _pids('prototype')

    start = time.time()

    _restart()

    assert client.get(read_timeout=10)['status'] == 200
    assert time.time() - start > 1.8, 'killed too early'

    assert stuck not in _pids()
    assert _wait(lambda: not prototypes & _pids('prototype')), (
        'the old prototype has not exited'
    )

    assert (
        wait_for_record(
            rf'"{NAME}" process {stuck} has not exited 2000 ms after it was '
            r'told to quit'
        )
        is not None
    )


def test_python_quit_timeout_restart_starting():
    """A restart while the process is still starting.  The router tells it to
    quit once it is ready, and it counts against "max" 1 from then on."""

    _load(
        'quit_slow_start',
        5,
        processes={"max": 1, "spare": 0, "idle_timeout": 60},
    )

    results = []

    def request():
        results.append(client.get(read_timeout=20)['status'])

    thread = threading.Thread(target=request)
    thread.start()

    assert _wait(lambda: len(_pids()) == 1)
    time.sleep(0.5)

    old = _pids()

    _restart()

    def replaced():
        pids = _pids()
        assert len(pids) <= 1, '"max" was passed'
        return pids and pids != old

    assert _wait(
        lambda: client.conf_get(
            f'/status/applications/{NAME}/processes/stopping'
        )
        == 1
    ), 'not in the status'
    assert _wait(replaced)

    thread.join(20)
    assert results == [200]


def test_python_quit_timeout_removed():
    _load()
    _stick()

    assert 'success' in client.conf({"listeners": {}, "applications": {}})

    assert _wait(lambda: not _pids() and not _pids('prototype')), (
        'processes of a removed application are left'
    )


def test_python_quit_timeout_disabled():
    _load(quit_timeout=0)

    stuck = _stick()

    _restart()

    time.sleep(3)

    assert stuck in _pids()


@pytest.mark.parametrize('quit_timeout, served', [(1, False), (10, True)])
def test_python_quit_timeout_request(quit_timeout, served):
    """The time counts from the QUIT, also while a request runs.  The headers
    are out already, so only the time tells whether the request was cut."""

    _load('delayed', quit_timeout)

    assert client.get()['status'] == 200

    results = []

    def request():
        start = time.time()

        client.get(
            headers={
                'Host': 'localhost',
                'X-Delay': '3',
                'Connection': 'close',
            },
            read_timeout=10,
        )
        results.append(time.time() - start)

    thread = threading.Thread(target=request)
    thread.start()

    time.sleep(0.5)

    _restart()

    thread.join(15)

    assert len(results) == 1, 'the request hung'
    assert (results[0] > 2.8) == served, f'it took {results[0]:.2f} s'

    assert client.get(read_timeout=10)['status'] == 200


def test_python_quit_timeout_exits():
    """A process that exits in time is not touched."""

    _load(quit_timeout=1, processes={"max": 2, "spare": 1})

    assert client.get()['status'] == 200

    for _ in range(3):
        old = _pids()

        _restart()

        assert _wait(lambda: not old & _pids(), 5), 'the old one is still here'
        assert client.get()['status'] == 200

    new = _pids()

    time.sleep(1.5)

    assert _pids() == new, 'a new process was killed'


def test_python_quit_timeout_validation():
    _load()

    path = f'applications/{NAME}/limits/quit_timeout'

    for value in ['-1', '2147484', '"1"', 'null']:
        assert 'error' in client.conf(value, path), value

    for value in ['0', '2147483']:
        assert 'success' in client.conf(value, path), value
