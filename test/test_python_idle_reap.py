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
  not be answered 503 at once (#1103);
- a process that does not exit after the QUIT counts against "max".  A new
  request gets a new process at once only if "max" allows it.  Otherwise it
  waits until the process has exited or was killed ("quit_timeout").

A client that leaves makes its process idle, but the script still runs:

- requests must not wait until a WSGI script ends;
- an ASGI application that ignores http.disconnect must be ended;
- a WebSocket that a stopping process took must not block other requests.
"""

import os
import re
import signal
import threading
import time

import pytest
from packaging import version

from conftest import unit_ps
from unit.applications.lang.python import ApplicationPython
from unit.applications.websockets import ApplicationWebsocket
from unit.option import option

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

NAME = 'idle_reap'
READ_TIMEOUT = 10


def _app_pids(name=NAME):
    out = unit_ps('-ax', '-o', 'pid', '-o', 'command')

    return {
        int(line.split()[0])
        for line in out.splitlines()
        if f'unit: "{name}" application' in line
    }


def _wait(predicate, timeout=10):
    deadline = time.time() + timeout

    while time.time() < deadline:
        value = predicate()

        if value:
            return value

        time.sleep(0.05)

    return None


def _status(name=NAME):
    return client.conf_get(f'/status/applications/{name}')


def _add_four_threads():
    """Adds a copy of the application with four threads on port 8081, so that
    one wait for the idle timer serves both.  Returns the two names."""

    app = client.conf_get(f'applications/{NAME}')
    name = f'{NAME}_4'

    assert 'success' in client.conf(
        {**app, "threads": 4}, f'applications/{name}'
    )
    assert 'success' in client.conf(
        {"pass": f"applications/{name}"}, 'listeners/*:8081'
    )

    return NAME, name


def _get(name, **kwargs):
    return client.get(port=8080 if name == NAME else 8081, **kwargs)


def _running_with(stopped, threads):
    """The processes that ran beside the stopped ones, {name: pid}, while the
    requests waited."""

    pids = set()

    while any(thread.is_alive() for thread in threads):
        for name, pid in stopped.items():
            pids_now = _app_pids(name)

            if pid in pids_now:
                pids |= pids_now

        time.sleep(0.05)

    return pids - set(stopped.values())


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


def _request(results, name):
    try:
        resp = _get(
            name,
            headers={'Host': 'localhost', 'Connection': 'close'},
            read_timeout=READ_TIMEOUT,
        )
        results.append(resp['status'])

    except BaseException as exc:  # noqa: BLE001
        results.append(repr(exc))


def _start_request(name=NAME):
    results = []
    thread = threading.Thread(target=_request, args=(results, name))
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
    """A request arrives after the timer stopped a process of four contexts.
    It must wait for the process, not be answered 503 at once, and another
    context takes it and answers it.  The timer must not stop the process a
    second time."""

    _load(4)

    pid = _start_one()

    os.kill(pid, signal.SIGSTOP)

    try:
        # The idle timer keeps a process while a request waits for one, so
        # the request goes into the queue after the QUIT.
        _wait_stopped()

        thread, results = _start_request()

        time.sleep(0.5)

        assert results == [], f'the request was answered at once: {results}'

        running = _status()['processes']['running']
        assert running == 1, f'running processes: {running}'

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


@pytest.mark.parametrize('threads', [1, 4])
def test_python_idle_reap_slow_exit(threads):
    """A process that the idle timer stopped has read the QUIT and takes long
    to exit, in an atexit handler here.  It takes no request any more, so a
    request that comes then must get a new process at once, if "max" allows
    one."""

    client.load(
        'idle_slow_exit',
        name=NAME,
        threads=threads,
        processes={"max": 2, "spare": 0, "idle_timeout": 1},
        limits={"timeout": 1},
    )

    pid = _start_one()

    _wait_stopped()

    # The process reads the QUIT and sleeps in its atexit handler.
    time.sleep(0.5)

    assert pid in _app_pids(), 'the process has exited already'

    start = time.time()
    status = client.get()['status']
    elapsed = time.time() - start

    assert status == 200, f'answered {status} after {elapsed:.2f} s'
    assert elapsed < 0.9, f'the request waited {elapsed:.2f} s'

    assert pid in _app_pids(), 'the process exited before the request'


def test_python_idle_reap_slow_exit_max():
    """As above, but "max" allows no other process.  The request must wait for
    the exit and then be served, not be answered 503 at once."""

    client.load(
        'idle_slow_exit',
        name=NAME,
        processes={"max": 1, "spare": 0, "idle_timeout": 1},
    )

    pid = _start_one()

    _wait_stopped()

    time.sleep(0.5)

    assert pid in _app_pids(), 'the process has exited already'

    thread, results = _start_request()

    assert _running_with({NAME: pid}, [thread]) == set(), '"max" was passed'

    _join(thread, results)


def _load_stuck(maximum, quit_timeout):
    """Two applications, with one thread and with four, whose processes do not
    exit after the QUIT: a thread that is not a daemon keeps the interpreter
    alive.  Returns the names with these processes."""

    client.load(
        'idle_stuck',
        name=NAME,
        threads=1,
        processes={"max": maximum, "spare": 0, "idle_timeout": 1},
        limits={"quit_timeout": quit_timeout},
    )

    stuck = {}

    for name in _add_four_threads():
        resp = _get(name, url='/?stuck')
        assert resp['status'] == 200, name
        stuck[name] = int(resp['headers']['X-Pid'])

    for name, pid in stuck.items():
        # The idle timeout, then the wait for the exit.
        assert _wait(
            lambda: _status(name)['processes']['running'] == 0, 10
        ), f'the process still counts as running: {name} {_status(name)}'

        assert pid in _app_pids(name), f'the process exited after all: {name}'

    return stuck


@pytest.mark.slow
def test_python_idle_reap_stuck_process(skip_alert, wait_for_record):
    """A process that does not exit after the QUIT counts against "max", so a
    request waits.  It must be killed after "quit_timeout", and the request
    must get a new process."""

    skip_alert(r'exited on signal 9')

    stuck = _load_stuck(maximum=1, quit_timeout=7)

    requests = [_start_request(name) for name in stuck]

    assert _running_with(stuck, [r[0] for r in requests]) == set(), (
        '"max" was passed'
    )

    for thread, results in requests:
        _join(thread, results)

    for name, pid in stuck.items():
        assert pid not in _app_pids(name), (
            f'the stuck process was not killed: {name}'
        )

        assert wait_for_record(
            fr'process {pid} has not exited 7000 ms after it was told to quit'
        ) is not None, name


@pytest.mark.slow
def test_python_idle_reap_stuck_process_removed(skip_alert):
    """The application can be removed while such a process still lives.  The
    process must not be left in the counts that a debug router asserts to be
    zero in nxt_router_free_app().  "quit_timeout" 0 lets it live."""

    skip_alert(r'exited on signal 9')

    stuck = _load_stuck(maximum=2, quit_timeout=0)

    try:
        for name, pid in stuck.items():
            # "max" allows another process.
            resp = _get(name, read_timeout=READ_TIMEOUT)
            assert resp['status'] == 200, name
            assert int(resp['headers']['X-Pid']) != pid, (
                f'the stuck process answered: {name}'
            )

            assert pid in _app_pids(name), (
                f'the process exited after all: {name}'
            )

        assert 'success' in client.conf(
            {"listeners": {}, "applications": {}}
        )

        # The router is still there to apply a configuration.
        assert 'success' in client.conf(
            {"listeners": {}, "applications": {}}
        ), 'the router died'

    finally:
        # Only a signal ends it.
        for pid in stuck.values():
            os.kill(pid, signal.SIGKILL)

    for name, pid in stuck.items():
        assert _wait(lambda: pid not in _app_pids(name)), (
            f'the stuck process did not exit: {name}'
        )


def _load_stream(module, threads=1, **kwargs):
    # The other tests of this file also run with a Python that has no ASGI.
    if module == 'asgi' and any(
        version.parse(v) < version.parse('3.5')
        for v in option.available['modules']['python']
    ):
        pytest.skip('ASGI needs Python 3.5')

    client.load(
        'idle_stream',
        name=NAME,
        module=module,
        threads=threads,
        processes={"max": 1, "spare": 0, "idle_timeout": 1},
        **kwargs,
    )


def _stream_and_leave(url='/stream', name=NAME):
    sock = _get(name, url=url, no_recv=True)

    resp = b''
    while b'\r\n\r\n' not in resp:
        resp += sock.recv(4096)

    sock.close()

    return int(re.search(rb'X-Pid: (\d+)', resp, re.I).group(1))


def _kill(pid, name=NAME):
    if pid in _app_pids(name):
        os.kill(pid, signal.SIGKILL)


@pytest.mark.slow
def test_python_idle_reap_abandoned_script(skip_alert):
    """The only process runs a script whose client has left, and it does not
    read the QUIT.  Requests that wait must get a new process once it was
    killed."""

    skip_alert(r'exited on signal 9')

    _load_stream('wsgi', limits={"quit_timeout": 2})

    pid = _stream_and_leave()

    try:
        resp = client.get(read_timeout=READ_TIMEOUT)

        assert resp['status'] == 200
        assert int(resp['headers']['X-Pid']) != pid

    finally:
        _kill(pid)


@pytest.mark.slow
def test_python_idle_reap_asgi_ignores_disconnect(skip_alert):
    """The graceful QUIT waits for a request that never ends.  The process
    must get a QUIT that does not wait.  One application has one thread, the
    other has four."""

    skip_alert(r'exited on signal 9')

    _load_stream('asgi')

    pids = {}

    try:
        for name in _add_four_threads():
            pids[name] = _stream_and_leave(name=name)

        for name, pid in pids.items():
            assert _wait(lambda: pid not in _app_pids(name), 15), (
                f'the process did not exit: {name} {_status(name)}'
            )

    finally:
        for name, pid in pids.items():
            _kill(pid, name)


@pytest.mark.slow
def test_python_idle_reap_unread_message(skip_alert):
    """Shared memory is short, so the router sends SHM_ACK to each context.
    The one that has stopped never reads it.  The process must exit."""

    skip_alert(r'exited on signal 9')

    _load_stream('asgi', 2, limits={"shm": 10485760})

    pid = _stream_and_leave(f'/stream?{32 * 1024 * 1024}')

    try:
        assert _wait(lambda: pid not in _app_pids(), 25), (
            f'the process did not exit: {_status()}'
        )

    finally:
        _kill(pid)


@pytest.mark.slow
def test_python_idle_reap_websocket(skip_alert):
    """A context of the stopped process takes a WebSocket.  Other requests
    must not wait until it closes."""

    skip_alert(r'exited on signal 9')

    _load_stream('asgi', 4, limits={"quit_timeout": 4})

    pid = _start_one()

    os.kill(pid, signal.SIGSTOP)

    try:
        _wait_stopped()

        ws = ApplicationWebsocket()
        sock = ws.get(
            headers={
                'Host': 'localhost',
                'Upgrade': 'websocket',
                'Connection': 'Upgrade',
                'Sec-WebSocket-Key': ws.key(),
                'Sec-WebSocket-Version': 13,
            },
            no_recv=True,
        )

        time.sleep(0.5)

    finally:
        os.kill(pid, signal.SIGCONT)

    sock.settimeout(READ_TIMEOUT)
    assert b' 101 ' in sock.recv(4096)

    thread, results = _start_request()
    _join(thread, results)

    sock.close()
