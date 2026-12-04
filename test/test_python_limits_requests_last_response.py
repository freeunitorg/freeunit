"""The last response of a process that exits at "limits": {"requests"}.

A process that reaches its request limit answers its last request and exits.
It sends the acknowledgement and the response to the port of a router worker
engine.  The REMOVE_PID that its exit causes goes to the main engine of the
router, and nothing ordered the two.  When the main engine was first, it
removed the process before the worker engine read the messages: the worker
engine found no port for the acknowledgement and answered 500, and found no
shared memory for the response ("failed to get mmap buffer").

The window opens when the worker engine reads its port late.  The test makes
that the usual case.  "listen_threads": 1 leaves one worker engine, so the
same engine has the client connections and the port.  A second listener
answers with "return".  One client sends it many pipelined requests in one
write, again and again.  The engine handles pipelined requests one after
another and does not poll between them ("h1p pipelining" in the debug log),
so it reads its port late.  Meanwhile a process takes its three requests,
answers them and exits, and its REMOVE_PID reaches the idle main engine.
Before the fix, most of the requests were answered 500.
"""

import threading

import pytest

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

ROUNDS = 4
BURST = 16
PIPELINED = 400


@pytest.fixture(autouse=True)
def setup_method_fixture():
    yield

    # The no-restart suite preserves /settings between tests.
    assert 'success' in client.conf_delete('settings/listen_threads')


def keep_engine_busy(stop, writes):
    one = b'GET / HTTP/1.1\r\nHost: localhost\r\n'
    req = (one + b'\r\n') * PIPELINED + one + b'Connection: close\r\n\r\n'

    while not stop.is_set():
        try:
            resp = client.http(
                req, raw=True, raw_resp=True, port=8081, read_timeout=10
            )

        except BaseException:  # noqa: BLE001
            return

        if resp.count('HTTP/1.1 200') == PIPELINED + 1:
            writes[0] += 1


def test_python_limits_requests_last_response(findall):
    client.load(
        'empty',
        limits={'requests': 3},
        processes={'spare': 0, 'max': 1},
    )

    assert 'success' in client.conf({"listen_threads": 1}, 'settings')
    assert 'success' in client.conf([{"action": {"return": 200}}], 'routes')
    assert 'success' in client.conf({"pass": "routes"}, 'listeners/*:8081')

    stop = threading.Event()
    writes = [0]
    busy = threading.Thread(target=keep_engine_busy, args=(stop, writes))
    busy.start()

    bad = []

    def get(statuses, i):
        try:
            statuses[i] = client.get(read_timeout=10)['status']

        except BaseException as exc:  # noqa: BLE001
            statuses[i] = repr(exc)

    try:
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

    finally:
        stop.set()
        busy.join()

    assert writes[0] > 0, 'the worker engine was not kept busy'
    assert not bad, f'{len(bad)} of {ROUNDS * BURST} requests failed: {bad[:5]}'
    assert not findall(r'failed to get mmap buffer'), 'lost response'
