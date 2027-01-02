"""Requests that pass "limits": {"timeout"} must not lift "processes": {"max"}.

A process that is blocked in such a request does not read a QUIT.  If the
idle timer gave back its slot, each request like this would add a process.
"""

import os
import signal
import subprocess
import time

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

NAME = 'timeout_max'


def app_pids():
    out = subprocess.check_output(['ps', '-ax', '-o', 'pid', '-o', 'command'])

    return [
        int(line.split()[0])
        for line in out.decode().splitlines()
        if f'unit: "{NAME}" application' in line
    ]


def test_python_timeout_max(skip_alert):
    skip_alert(r'exited on signal 9')

    client.load(
        'delayed',
        name=NAME,
        processes={'max': 1, 'spare': 0, 'idle_timeout': 1},
        limits={'timeout': 1},
    )

    def blocked():
        return client.get(
            headers={
                'Host': 'localhost',
                'X-Parts': '2',
                'X-Delay': '60',
                'Content-Length': '2',
                'Connection': 'close',
            },
            body='ab',
        )

    try:
        blocked()

        pids = app_pids()
        assert len(pids) == 1, 'one process'

        # idle_timeout, and the 5 seconds that a stopped process gets.
        time.sleep(8)

        blocked()

        assert app_pids() == pids, 'no process over "max"'

    finally:
        for pid in app_pids():
            os.kill(pid, signal.SIGKILL)
