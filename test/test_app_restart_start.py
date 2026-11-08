"""A restart that meets the start of a worker leaves no process missing."""

import os
import signal
import subprocess
import time

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()


def workers():
    out = subprocess.check_output(['ps', 'ax', '-o', 'pid=,ppid=,args='])
    rows = [line.split(None, 2) for line in out.decode().splitlines()]
    proto = {r[0] for r in rows if 'unit: "empty" prototype' in r[-1]}

    return {int(r[0]) for r in rows if r[1] in proto}


def started():
    processes = client.conf_get('/status/applications/empty/processes')

    return processes['running'], processes['starting']


def wait_for(check, timeout=10):
    end = time.time() + timeout

    while not check() and time.time() < end:
        time.sleep(0.1)

    return check()


def test_app_restart_during_start(skip_alert, unit_pid):
    """Main is stopped, so that a new worker waits for the reply of main."""

    # The killed worker got no request, so its exit counts for the restart
    # back-off and the next start waits.
    skip_alert(
        r'exited on signal 9',
        r'sendmsg.*failed',
        r"app 'empty': a process exited before it answered anything",
    )

    client.load('empty', processes=2)

    old = workers()
    assert len(old) == 2, 'two workers'

    os.kill(unit_pid, signal.SIGSTOP)

    try:
        os.kill(max(old), signal.SIGKILL)

        assert wait_for(lambda: len(workers() - old) == 1), 'worker starts'
        old |= workers()

        assert 'success' in client.conf_get(
            '/control/applications/empty/restart'
        ), 'restart'

        assert wait_for(lambda: not workers()), 'old workers exit'

    finally:
        os.kill(unit_pid, signal.SIGCONT)

    assert wait_for(lambda: started() == (2, 0)), 'two workers after restart'
