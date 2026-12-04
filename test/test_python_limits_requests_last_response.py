"""The last response of a process that exits at "limits": {"requests"}.

A process that reaches its request limit answers its last request and exits.
It sends the acknowledgement and the response to the port of a router worker
engine.  The REMOVE_PID that its exit causes goes to the main engine of the
router, and nothing ordered the two.  When the main engine was first, it
removed the process before the worker engine read the messages: the worker
engine found no port for the acknowledgement and answered 500, and found no
shared memory for the response ("failed to get mmap buffer").

Bursts of concurrent requests keep the worker engines busy while processes
exit, which opens that window often enough to hit it in a few seconds.
"""

import threading

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

ROUNDS = 50
BURST = 16


def test_python_limits_requests_last_response(findall):
    client.load(
        'empty',
        limits={'requests': 3},
        processes={'spare': 0, 'max': 1},
    )

    bad = []

    def get(statuses, i):
        try:
            statuses[i] = client.get(read_timeout=10)['status']

        except BaseException as exc:  # noqa: BLE001
            statuses[i] = repr(exc)

    for n in range(ROUNDS):
        statuses = [None] * BURST

        threads = [
            threading.Thread(target=get, args=(statuses, i))
            for i in range(BURST)
        ]

        for t in threads:
            t.start()

        for t in threads:
            t.join()

        bad += [(n, s) for s in statuses if s != 200]

    assert not bad, f'{len(bad)} of {ROUNDS * BURST} requests failed: {bad[:5]}'
    assert not findall(r'failed to get mmap buffer'), 'lost response'
