"""A request with a big body on a process whose queue is never empty.

The router sends a big body after the request, through the socket of the
process.  The process has to read it while other requests wait in the queue
of the application, or the request waits until the load ends.
"""

import threading
import time

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

BODY_SIZE = 100000


def test_python_body_not_starved():
    client.load('body_wait', processes=1)

    assert client.get()['status'] == 200, 'init'

    stop = threading.Event()
    served = []

    def load():
        while not stop.is_set():
            served.append(client.get()['status'])

    threads = [threading.Thread(target=load) for _ in range(4)]

    # The load ends by itself, so a starved request does not hang the test.
    timer = threading.Timer(8, stop.set)
    timer.start()

    for thread in threads:
        thread.start()

    try:
        time.sleep(0.5)

        resp = client.post(body='x' * BODY_SIZE, read_timeout=20)
        under_load = not stop.is_set()

    finally:
        timer.cancel()
        stop.set()

        for thread in threads:
            thread.join()

    assert resp['status'] == 200, 'status'
    assert resp['body'] == str(BODY_SIZE), 'whole body'
    assert under_load, 'the body is read while other requests wait'
    assert set(served) == {200}, 'the load is served'
