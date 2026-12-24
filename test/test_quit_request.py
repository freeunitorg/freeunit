"""The router exits before an application has answered.

The application process then cannot send its answer.  It must finish the
request and exit, not send the released buffer of the answer again.
"""

import os
import signal
import subprocess
import time

import pytest

from conftest import unit_instance
from unit.applications.lang.php import ApplicationPHP
from unit.log import Log

prerequisites = {'modules': {'php': 'any'}}

client = ApplicationPHP()


def test_quit_during_request(requires_restart, unit_pid, skip_alert):
    skip_alert(r'sendmsg.+failed')

    client.load('late_body')

    sock = client.get(
        headers={'Host': 'localhost', 'X-Delay': '2', 'Connection': 'close'},
        no_recv=True,
    )
    time.sleep(1)

    os.kill(unit_pid, signal.SIGTERM)

    try:
        assert unit_instance['process'].wait(10) == 0, 'exit code'

    except subprocess.TimeoutExpired:
        pytest.fail('main did not exit')

    sock.close()

    assert Log.findall(r'exited on signal') == [], 'application crashed'

    # Whether the second use of the buffer crashes depends on the allocator,
    # but each try to send it leaves a line with its size.
    failed = Log.findall(r'\[unit\] sendmsg\(\d+, (\d+)\) failed')

    assert failed, 'the answer was not sent'
    assert len(failed) == len(set(failed)), 'the answer was sent once'
