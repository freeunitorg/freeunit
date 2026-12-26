"""Unit exits when the quit meets the start or the exit of a process.

Each test stops processes with SIGSTOP, so that the messages and the signals
arrive in the order that hung Unit.
"""

import os
import signal
import subprocess
import time

import pytest

from conftest import pid_by_name, unit_instance
from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

QUIT_SIGNALS = [signal.SIGTERM, signal.SIGQUIT]


def wait_for_state(pid, state):
    cmd = ['ps', '-o', 'state=', '-p', str(pid)]

    for _ in range(200):
        if subprocess.check_output(cmd).decode().startswith(state):
            return

        time.sleep(0.05)

    pytest.fail(f'process {pid} did not get to the state {state}')


def stop(pid):
    """Send SIGSTOP and wait until the process has stopped."""

    os.kill(pid, signal.SIGSTOP)
    wait_for_state(pid, 'T')


def assert_main_exits():
    try:
        assert unit_instance['process'].wait(10) == 0, 'exit code'

    except subprocess.TimeoutExpired:
        pytest.fail('main did not exit')


@pytest.mark.parametrize('signo', QUIT_SIGNALS)
def test_quit_before_prototype_start(requires_restart, unit_pid, signo):
    """Main reads START_PROCESS after the signal: it starts no prototype."""

    client.load('empty')

    stop(unit_pid)
    os.kill(unit_pid, signo)

    sock = client.get(no_recv=True)
    time.sleep(1)

    os.kill(unit_pid, signal.SIGCONT)

    assert_main_exits()
    sock.close()


@pytest.mark.parametrize('signo', QUIT_SIGNALS)
def test_quit_children_gone(requires_restart, unit_pid, signo):
    """The QUIT messages of main fail, because all its children have exited.

    A signal to the process group can do this.
    """

    children = [int(pid_by_name(name)) for name in ('controller', 'router')]

    stop(unit_pid)

    for pid in children:
        os.kill(pid, signal.SIGTERM)

    # Main is stopped and does not reap them, so they stay as zombies.
    for pid in children:
        wait_for_state(pid, 'Z')

    os.kill(unit_pid, signo)
    os.kill(unit_pid, signal.SIGCONT)

    assert_main_exits()
