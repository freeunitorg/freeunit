"""A second stop signal does not end main before its children.

Main waits for its children after the first SIGTERM or SIGQUIT.  A second
signal used to end main at once and leave the prototype and the busy worker
running, without a pid file and a control socket.
"""

import os
import signal
import subprocess
import time

import pytest

from conftest import unit_instance
from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

SIGNALS = [
    (signal.SIGTERM, signal.SIGTERM),
    (signal.SIGQUIT, signal.SIGTERM),
    (signal.SIGQUIT, signal.SIGQUIT),
]


def group_processes(pgid):
    """The unitd processes in the process group pgid."""

    out = subprocess.check_output(['ps', '-e', '-o', 'pgid=,args=']).decode()

    return [
        line
        for line in out.splitlines()
        if int(line.split(None, 1)[0]) == pgid and 'unit: ' in line
    ]


def wait_for_exit(pgid, name):
    for _ in range(100):
        if not any(name in line for line in group_processes(pgid)):
            return

        time.sleep(0.05)

    pytest.fail(f'{name} did not exit')


@pytest.mark.parametrize('first, second', SIGNALS)
def test_second_stop_signal(
    requires_restart, unit_pid, wait_for_record, first, second
):
    client.load('delayed')

    sock = client.get(
        headers={'Host': 'localhost', 'X-Delay': '4', 'Connection': 'close'},
        no_recv=True,
    )

    time.sleep(1)

    pgid = os.getpgid(unit_pid)

    os.kill(unit_pid, first)

    # The router exits on the QUIT from main: the first signal is handled,
    # and the second one cannot merge with it.
    wait_for_exit(pgid, 'unit: router')

    os.kill(unit_pid, second)

    try:
        unit_instance['process'].wait(15)

    except subprocess.TimeoutExpired:
        pytest.fail('main did not exit')

    # The worker still answers the 4 s request when a main that does not
    # wait for it exits: nothing of the group may outlive main.
    left = group_processes(pgid)

    sock.close()

    assert not left, f'unitd processes left after main: {left}'

    assert wait_for_record(r"already exiting", wait=1) is not None
