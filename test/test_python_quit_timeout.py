"""A process that does not exit after a QUIT is killed ("quit_timeout").

The prototype keeps the time, so it does not matter who sent the QUIT: the
idle timer (test_python_idle_reap.py), a restart of the application, or a new
configuration without it.
"""

import json
import os
import shutil
import signal
import sys
import tempfile
import threading
import time
from pathlib import Path

import pytest

from conftest import unit_ps
from conftest import unit_run
from conftest import unit_stop
from unit.applications.lang.python import ApplicationPython
from unit.status import Status

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

NAME = 'quit_timeout'


def _pids(kind='application'):
    out = unit_ps('-ax', '-o', 'pid', '-o', 'command')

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
    """Make the process one that never exits by itself.  Not for a pid
    namespace, where it has another pid."""

    resp = client.get(url='/?stuck')
    assert resp['status'] == 200

    return int(resp['headers']['X-Pid'])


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

    _stick()
    (stuck,) = _pids()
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


@pytest.mark.slow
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


def test_python_quit_timeout_prefork(wait_for_record):
    """The idle timer stops a process that was started with the configuration,
    not for a request."""

    _load(processes={"max": 2, "spare": 1, "idle_timeout": 2})

    assert _wait(lambda: len(_pids()) == 1)
    prefork = _pids()

    assert {_stick()} == prefork
    assert _wait(
        lambda: client.conf_get(f'/status/applications/{NAME}/processes/idle')
        == 2
    ), 'no second process'

    # The spare process that takes a request gives its place to the other one.
    # Then it is the one that the idle timer stops.  The other one is stopped
    # meanwhile, or it could take every request.
    (other,) = _pids() - prefork
    os.kill(other, signal.SIGSTOP)

    try:
        assert {int(client.get()['headers']['X-Pid'])} == prefork
    finally:
        os.kill(other, signal.SIGCONT)

    assert (
        wait_for_record(
            rf'process {prefork.pop()} has not exited 2000 ms after it was '
            r'told to quit'
        )
        is not None
    )


@pytest.mark.parametrize('spare', [0, 1])
def test_python_quit_timeout_restart_max(spare):
    """An old process that stays does not read the requests of after the
    restart.  "max" allows another one, so a request must not wait for it."""

    _load(
        quit_timeout=0,
        processes={"max": 2, "spare": spare, "idle_timeout": 60},
    )

    stuck = _stick()

    _restart()

    resp = client.get(read_timeout=10)
    assert resp['status'] == 200
    assert resp['headers']['X-Pid'] != str(stuck)

    processes = client.conf_get(f'/status/applications/{NAME}/processes')
    assert (processes['running'], processes['stopping']) == (1, 1), processes
    assert stuck in _pids()


@pytest.mark.slow
def test_python_quit_timeout_start_expired(temp_dir, skip_alert):
    """A process that stays after the QUIT and one that "start_timeout" gave up
    on hold "max".  A request that waits must be served once the second one is
    gone."""

    skip_alert(r'start_timeout')

    hang_file = f'{temp_dir}/quit_start_hang'

    client.load(
        'quit_start_hang',
        name=NAME,
        limits={"quit_timeout": 0, "start_timeout": 1},
        processes={"max": 2, "spare": 0, "idle_timeout": 60},
        environment={"HANG_FILE": hang_file},
    )

    stuck = _stick()

    with open(hang_file, 'w', encoding='utf-8'):
        pass

    _restart()

    assert client.get(read_timeout=10)['status'] == 503, 'the start expires'

    os.remove(hang_file)

    resp = client.get(read_timeout=15)
    assert resp['status'] == 200
    assert resp['headers']['X-Pid'] != str(stuck)
    assert stuck in _pids()


@pytest.mark.parametrize('quit_timeout, served', [(1, False), (10, True)])
def test_python_quit_timeout_request(quit_timeout, served, wait_for_record):
    """The time counts from the QUIT, also while a request runs.  The
    application sends half of the body, waits, and sends the other half."""

    _load('delayed', quit_timeout)

    assert client.get()['status'] == 200

    old = _pids()
    assert len(old) == 1

    sock = client.post(
        headers={
            'Host': 'localhost',
            'X-Parts': '2',
            'X-Delay': '2',
            'Connection': 'close',
        },
        body='0123456789',
        no_recv=True,
    )
    sock.settimeout(10)

    resp = b''
    while not resp.endswith(b'01234'):
        data = sock.recv(1024)
        assert data, resp
        resp += data

    _restart()

    while data:
        data = sock.recv(1024)
        resp += data

    sock.close()

    assert resp.endswith(b'0123456789' if served else b'\r\n01234')

    if not served:
        assert (
            wait_for_record(rf'process {old.pop()} has not exited 1000 ms')
            is not None
        )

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


def test_python_quit_timeout_stored(
    requires_restart, monkeypatch, wait_for_record
):
    """unitd loads a stored configuration with a number out of the range, and
    uses the largest one: no timer that fires again and again."""

    _load()

    conf = client.conf_get()
    conf['applications'][NAME]['limits']['quit_timeout'] = -1

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    (statedir / 'conf.json').write_text(json.dumps(conf))

    # The stored configuration has an application, see unit_run().
    monkeypatch.setattr(Status, '_check_zeros', lambda: None)

    def ticks(pid):
        stat = Path(f'/proc/{pid}/stat').read_text().rpartition(')')[2]
        return sum(int(n) for n in stat.split()[11:13])

    try:
        unit_run(state_dir=str(statedir))

        assert wait_for_record(
            r'\[warn\].+"quit_timeout" number out of the range .+ '
            r'the largest number is used'
        ), 'warning'

        pid = _stick()
        (proto,) = _pids('prototype')

        _restart()

        if sys.platform == 'linux':
            time.sleep(0.5)
            before = ticks(proto)
            time.sleep(1)
            assert ticks(proto) - before < 20, 'the prototype is busy'

        assert pid in _pids(), 'killed at once'

        os.kill(pid, signal.SIGKILL)

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)
