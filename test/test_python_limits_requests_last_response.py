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
import time

import pytest

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

ROUNDS = 4
BURST = 16
PIPELINED = 400
ENGINE_ROUNDS = 12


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
            continue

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


def test_python_limits_requests_last_response_engine_exit(findall):
    """The same with worker engines that end while they hold a response.

    A lower "listen_threads" ends worker engines.  Such an engine is no longer
    in the configuration, but it still reads its port until its thread ends,
    so the removal of the process must wait for it, too.  It must not wait for
    a thread that has ended.

    A new connection of an engine that ends can get 408, and a request that
    finds no process can get 503.  Every other request must get its own body
    back, whole.
    """
    client.load(
        'mirror',
        limits={'requests': 2},
        processes={'spare': 0, 'max': 2},
    )

    assert 'success' in client.conf([{"action": {"return": 200}}], 'routes')
    assert 'success' in client.conf({"pass": "routes"}, 'listeners/*:8081')

    stop = threading.Event()
    busy = [
        threading.Thread(target=keep_engine_busy, args=(stop, [0]))
        for _ in range(3)
    ]

    for t in busy:
        t.start()

    statuses = []

    def post(n, i):
        body = f'{n}-{i};' * 1000

        try:
            resp = client.post(body=body, read_timeout=10)
            status = resp['status']

            if status == 200 and resp['body'] != body:
                status = f'200 with a wrong body, {len(resp["body"])} bytes'

        except BaseException as exc:  # noqa: BLE001
            status = repr(exc)

        statuses.append(status)

    try:
        for n in range(ENGINE_ROUNDS):
            assert 'success' in client.conf({"listen_threads": 3}, 'settings')

            threads = [
                threading.Thread(target=post, args=(n, i))
                for i in range(BURST)
            ]

            for t in threads:
                t.start()

            time.sleep(0.002 * (n % 5))

            assert 'success' in client.conf({"listen_threads": 1}, 'settings')

            for t in threads:
                t.join()

    finally:
        stop.set()

        for t in busy:
            t.join()

    assert statuses.count(200) > 0, 'no request was answered'
    assert len(statuses) == ENGINE_ROUNDS * BURST, 'a request has no result'

    bad = [s for s in statuses if s not in (200, 408, 503)]
    assert not bad, f'{len(bad)} of {len(statuses)} requests failed: {bad[:5]}'

    assert not findall(r'failed to get mmap buffer'), 'lost response'

    # A removal that waits for ever keeps the exited process in the count.
    for _ in range(50):
        status = client.conf_get('/status/applications/mirror/processes')

        if status['running'] == 0 and status['starting'] == 0:
            break

        client.get(read_timeout=10)
        time.sleep(0.1)

    else:
        assert False, f'an exited process was not removed: {status}'
