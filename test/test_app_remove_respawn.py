"""A worker that exits just after its application is removed.

With "processes": 1 the application keeps one spare process, so when a
worker leaves, here at "limits": {"requests"}, the router starts a
replacement.  A reconfiguration that removes the application drops its last
reference on a worker engine of the router, which posts the free to the main
engine.  When the worker's exit was handled on the main engine before that
free ran, the replacement start took a reference from zero and dropped it
again: the application was freed there, and the posted free then crashed the
router (SIGSEGV in pthread_mutex_lock()).

"spare": 0, the default of the test helpers, starts no replacement for an
idle exit, so it does not hit this.  The window is short, and where it falls
depends on the build and on the machine: the cycle is repeated, with a pause
before the removal that sweeps from 0 to 12 ms in steps of 0.5 ms.  On an
x86_64 host the crash came with a pause of 1 to 5.5 ms, on an aarch64 host
with a sanitizer build at 7.5 to 9 ms.
"""

import time

import pytest

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

CYCLES = 200

# The pause before the removal: 0 to 12 ms, in steps of 0.5 ms.
PAUSE_STEP = 0.0005
PAUSE_STEPS = 25


@pytest.mark.slow
def test_app_remove_respawn_race(findall, skip_alert):
    # A replacement worker can exit before main reads its WHOAMI, and its
    # prototype with it.  Main then reports that the parent is gone and sends
    # no answer.  A prototype that quits waits for its workers first, so no
    # worker is left waiting for that answer.
    skip_alert(r'whoami: parent process \d+ not found$')

    client.load('threads', processes=1, limits={'requests': 2})

    conf = client.conf_get()

    for i in range(CYCLES):
        if i:
            assert 'success' in client.conf(conf), f'cycle {i}'

        assert client.get()['status'] == 200, f'cycle {i}'

        # The worker exits right after this response.  The delay lets the
        # router read the acknowledgement long before the exit.  The router
        # can still handle the exit before the response and answer 500
        # (https://github.com/freeunitorg/freeunit/pull/1051); here it only
        # has to survive it.  Narrow this to 200 once that fix is in.
        r = client.get(headers={'Host': 'localhost', 'X-Delay': '0.02'})
        assert r['status'] in (200, 500), f'cycle {i}'

        time.sleep(PAUSE_STEP * (i % PAUSE_STEPS))

        assert 'success' in client.conf(
            {"listeners": {}, "applications": {}}
        ), f'cycle {i}'

        assert not findall(r'exited on signal'), f'cycle {i}'
