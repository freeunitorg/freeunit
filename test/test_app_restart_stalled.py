"""An old prototype gets its QUIT, even if it does not read for a while."""

import os
import signal
import sys
import time

import pytest
from conftest import pid_by_name
from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

# Each busy spare process is replaced, and this many start messages do not
# fit into a port socket with the default buffer size.
SPARE = 330


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False

    return True


def running():
    return client.conf_get('/status/applications/delayed/processes/running')


def wait_for(check, timeout=30):
    end = time.time() + timeout

    while not check() and time.time() < end:
        time.sleep(0.2)

    return check()


@pytest.mark.skipif(
    sys.platform != 'linux', reason='a full port socket differs elsewhere'
)
@pytest.mark.parametrize('action', ['restart', 'remove'])
def test_app_quit_stalled_prototype(skip_alert, action):
    skip_alert(r'sendmsg.*failed')

    client.load('delayed', processes={'max': 700, 'spare': SPARE})
    assert client.get()['status'] == 200
    assert wait_for(lambda: running() >= SPARE), 'spare processes'

    proto = int(pid_by_name('unit: "delayed" prototype'))
    socks = []

    os.kill(proto, signal.SIGSTOP)

    try:
        for _ in range(SPARE):
            socks.append(
                client.get(
                    headers={'Host': 'localhost', 'X-Delay': '3'},
                    no_recv=True,
                )
            )

        # The busy processes take the spare ones, which are then replaced.
        time.sleep(1)

        if action == 'restart':
            assert 'success' in client.conf_get(
                '/control/applications/delayed/restart'
            ), 'restart'

        else:
            assert 'success' in client.conf(
                {"listeners": {}, "applications": {}}
            ), 'remove'

    finally:
        os.kill(proto, signal.SIGCONT)

        for sock in socks:
            sock.close()

    assert wait_for(lambda: not alive(proto)), 'old prototype exits'
