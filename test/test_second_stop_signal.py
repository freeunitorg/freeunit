"""A stop signal that comes while main exits.

Main waits for its children after the first SIGTERM or SIGQUIT.  A second
signal used to end main at once and leave the prototype and the busy worker
running, without a pid file and a control socket.

Now a second SIGQUIT is ignored, and so is a SIGTERM or SIGINT that comes
again at once.  A later SIGTERM or SIGINT makes the exit one step stricter:
a graceful exit becomes the fast one, and a fast exit kills the processes
that are left.  Main still exits after its children.
"""

import os
import signal
import subprocess
import time
from pathlib import Path

import pytest

from conftest import unit_instance
from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

IGNORED = r'signal \d+ ignored, already exiting'
FAST = r'signal \d+ received, the graceful exit becomes fast'
KILL = r'signal \d+ received again, killing the processes that are left'

# Main and the prototype log the processes that they kill as alerts.
KILLED = r'process \d+ (\(isolated \d+\) )?exited on signal 9'

# NXT_MAIN_EXIT_STEP and a margin: a SIGTERM or SIGINT that comes later than
# this after the step before is not ignored.
STEP = 0.7

# The second signal and what main logs for it.  A second SIGTERM kills if
# the test was too slow to send it at once.
SIGNALS = [
    pytest.param(
        signal.SIGTERM, signal.SIGTERM, f'{IGNORED}|{KILL}', id='15-15'
    ),
    pytest.param(signal.SIGQUIT, signal.SIGTERM, FAST, id='3-15'),
    pytest.param(signal.SIGQUIT, signal.SIGQUIT, IGNORED, id='3-3'),
]

# The last signal of each list ends main although the worker never ends
# its request.  No signal before it does.
HUNG = [
    [signal.SIGTERM, signal.SIGTERM],
    [signal.SIGINT, signal.SIGINT],
    [signal.SIGQUIT, signal.SIGTERM, signal.SIGTERM],
    [signal.SIGQUIT, signal.SIGQUIT, signal.SIGTERM, signal.SIGINT],
]


def group_processes(pgid):
    """The unitd processes in the process group pgid, as (pid, title)."""

    out = subprocess.check_output(
        ['ps', '-e', '-o', 'pid=,pgid=,args=']
    ).decode()

    procs = []

    for line in out.splitlines():
        pid, group, args = line.split(None, 2)

        if int(group) == pgid and 'unit: ' in args:
            procs.append((int(pid), args))

    return procs


def process_pid(pgid, name):
    pids = [pid for pid, args in group_processes(pgid) if name in args]

    assert len(pids) == 1, f'one {name} process'

    return pids[0]


def wait_for_exit(pgid, name):
    for _ in range(100):
        if not any(name in args for _, args in group_processes(pgid)):
            return

        time.sleep(0.05)

    pytest.fail(f'{name} did not exit')


def start_request(delay, **kwargs):
    """Send a request that the worker serves for delay seconds."""

    client.load('delayed', **kwargs)

    # The application writes the body, which is the response, and then
    # sleeps: once the response has come, the worker runs the request.
    sock = client.post(
        headers={
            'Host': 'localhost',
            'X-Delay': str(delay),
            'Content-Length': '1',
            'Connection': 'close',
        },
        body='x',
        no_recv=True,
    )

    sock.settimeout(15)

    assert sock.recv(64).startswith(b'HTTP/1.1 200'), 'request in the worker'

    return sock


def wait_for_main():
    try:
        return unit_instance['process'].wait(15)

    except subprocess.TimeoutExpired:
        pytest.fail('main did not exit')


def check_exit(left, code, temp_dir):
    assert not left, f'unitd processes left after main: {left}'
    assert code == 0, 'exit code'
    assert not Path(f'{temp_dir}/unit.pid').exists(), 'pid file'
    assert not Path(f'{temp_dir}/control.unit.sock').exists(), 'control socket'


@pytest.mark.parametrize('first, second, record', SIGNALS)
def test_second_stop_signal(
    requires_restart,
    unit_pid,
    temp_dir,
    skip_alert,
    wait_for_record,
    first,
    second,
    record,
):
    skip_alert(KILLED)

    sock = start_request(4)

    pgid = os.getpgid(unit_pid)

    os.kill(unit_pid, first)

    # The controller exits on the QUIT from main: the first signal is
    # handled, and the second one cannot merge with it.  The router is not
    # such a mark: after a graceful QUIT it can wait for the request.
    wait_for_exit(pgid, 'unit: controller')

    os.kill(unit_pid, second)

    code = wait_for_main()

    # The worker still answers the 4 s request when a main that does not
    # wait for it exits: nothing of the group may outlive main.
    left = group_processes(pgid)

    sock.close()

    check_exit(left, code, temp_dir)

    assert wait_for_record(record, wait=1) is not None


@pytest.mark.parametrize(
    'signals', HUNG, ids=lambda s: '-'.join(str(int(sig)) for sig in s)
)
def test_stop_signals_kill_hung_worker(
    requires_restart, unit_pid, temp_dir, skip_alert, wait_for_record, signals
):
    """SIGTERM or SIGINT, sent again, ends a worker that does not exit."""

    skip_alert(KILLED)

    sock = start_request(3600)

    pgid = os.getpgid(unit_pid)
    main = unit_instance['process']

    mode = None

    for sig in signals:
        os.kill(unit_pid, sig)

        if mode is None:
            mode = 'graceful' if sig == signal.SIGQUIT else 'fast'
            wait_for_exit(pgid, 'unit: controller')

        elif sig == signal.SIGQUIT:
            assert wait_for_record(IGNORED, wait=50) is not None

        elif mode == 'graceful':
            mode = 'fast'
            assert wait_for_record(FAST, wait=50) is not None

        else:
            # The last signal: the processes that are left are killed.
            break

        time.sleep(STEP)

        assert main.poll() is None, f'main exited on signal {int(sig)}'
        assert any(
            'application' in args for _, args in group_processes(pgid)
        ), f'the worker ended on signal {int(sig)}'

    code = wait_for_main()

    left = group_processes(pgid)

    sock.close()

    check_exit(left, code, temp_dir)

    assert wait_for_record(KILL, wait=1) is not None
    assert (
        wait_for_record(r'app process \d+ did not exit; killing it', wait=1)
        is not None
    )


def test_stop_signals_kill_hung_worker_pid_namespace(
    requires_restart, require, unit_pid, temp_dir, skip_alert
):
    """The prototype is the init of a pid namespace and kills by its pids."""

    require({'privileged_user': True, 'features': {'isolation': ['pid']}})

    skip_alert(KILLED)

    sock = start_request(3600, isolation={'namespaces': {'pid': True}})

    pgid = os.getpgid(unit_pid)
    main = unit_instance['process']

    os.kill(unit_pid, signal.SIGTERM)

    wait_for_exit(pgid, 'unit: controller')

    time.sleep(STEP)

    assert main.poll() is None, 'main exited on the first SIGTERM'

    os.kill(unit_pid, signal.SIGTERM)

    code = wait_for_main()

    left = group_processes(pgid)

    sock.close()

    check_exit(left, code, temp_dir)


def test_stop_signal_twice_at_once(
    requires_restart, unit_pid, temp_dir, skip_alert, wait_for_record, findall
):
    """A supervisor can send SIGTERM twice at once: that does not kill."""

    skip_alert(KILLED)

    sock = start_request(3600)

    pgid = os.getpgid(unit_pid)
    main = unit_instance['process']

    start = time.monotonic()

    os.kill(unit_pid, signal.SIGTERM)

    # The first signal is handled, so the second one cannot merge with it.
    wait_for_exit(pgid, 'unit: controller')

    os.kill(unit_pid, signal.SIGTERM)

    # Main got the two signals in less than NXT_MAIN_EXIT_STEP, unless the
    # test or main was too slow.
    at_once = time.monotonic() - start < 0.25

    if at_once:
        assert wait_for_record(IGNORED, wait=50) is not None

    time.sleep(STEP)

    if at_once:
        assert main.poll() is None, 'main exited'
        assert any(
            'application' in args for _, args in group_processes(pgid)
        ), 'the worker ended'
        assert not findall(KILL), 'no kill'

    os.kill(unit_pid, signal.SIGTERM)

    code = wait_for_main()

    left = group_processes(pgid)

    sock.close()

    check_exit(left, code, temp_dir)

    assert wait_for_record(KILL, wait=1) is not None


def test_stop_signals_to_group_kill_hung_worker(
    requires_restart, unit_pid, temp_dir, skip_alert
):
    """Ctrl+C twice with --no-daemon: each process gets SIGINT itself."""

    skip_alert(KILLED)

    sock = start_request(3600)

    pgid = os.getpgid(unit_pid)
    main = unit_instance['process']

    # The test harness starts unitd as the leader of its own group.
    assert pgid == unit_pid

    os.killpg(pgid, signal.SIGINT)

    wait_for_exit(pgid, 'unit: controller')
    wait_for_exit(pgid, 'unit: router')

    time.sleep(STEP)

    assert main.poll() is None, 'main exited on the first SIGINT'

    os.killpg(pgid, signal.SIGINT)

    code = wait_for_main()

    left = group_processes(pgid)

    sock.close()

    check_exit(left, code, temp_dir)


@pytest.mark.parametrize('name', ['router', 'controller'])
def test_stop_signals_kill_stopped_child(
    requires_restart, unit_pid, temp_dir, skip_alert, name
):
    """Main kills a child of its own that does not read its QUIT."""

    skip_alert(KILLED)

    client.load('delayed')

    pgid = os.getpgid(unit_pid)
    main = unit_instance['process']

    os.kill(process_pid(pgid, f'unit: {name}'), signal.SIGSTOP)

    os.kill(unit_pid, signal.SIGTERM)

    wait_for_exit(
        pgid, 'unit: controller' if name == 'router' else 'unit: router'
    )

    time.sleep(STEP)

    assert main.poll() is None, 'main exited before the stopped process'

    os.kill(unit_pid, signal.SIGTERM)

    code = wait_for_main()

    check_exit(group_processes(pgid), code, temp_dir)


def test_stop_signals_kill_stopped_prototype(
    requires_restart, unit_pid, temp_dir, skip_alert, wait_for_record
):
    """One more signal kills a prototype that does not kill its worker.

    Main then exits.  The worker is left: only its parent can signal it.
    """

    skip_alert(KILLED)

    sock = start_request(3600)

    pgid = os.getpgid(unit_pid)
    main = unit_instance['process']

    worker = process_pid(pgid, 'application')

    os.kill(process_pid(pgid, 'prototype'), signal.SIGSTOP)

    os.kill(unit_pid, signal.SIGTERM)

    wait_for_exit(pgid, 'unit: controller')

    time.sleep(STEP)

    os.kill(unit_pid, signal.SIGTERM)

    assert wait_for_record(KILL, wait=50) is not None

    time.sleep(STEP)

    assert main.poll() is None, 'main exited before the stopped prototype'

    os.kill(unit_pid, signal.SIGTERM)

    code = wait_for_main()

    left = [pid for pid, _ in group_processes(pgid)]

    # The test started this process, so it stops it.
    if worker in left:
        os.kill(worker, signal.SIGKILL)
        left.remove(worker)

    sock.close()

    check_exit(left, code, temp_dir)
