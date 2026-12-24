"""An application is restarted while requests wait in its shared queue.

The old processes read the old queue and quit, so the new processes must
serve the waiting requests: each one gets 200 and runs once.
"""

import socket
import threading
import time
from pathlib import Path

from unit.applications.lang.python import ApplicationPython
from unit.option import option

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

WAITING = 3
READ_TIMEOUT = 15


def _lines(path):
    try:
        with open(path, encoding='utf-8') as f:
            return f.read().split()

    except FileNotFoundError:
        return []


class Requests:
    def __init__(self):
        self.log = f'{option.temp_dir}/restart.log'
        self.results = {}
        self.threads = []

    def _headers(self, tag, delay, gate=''):
        return {
            'Host': 'localhost',
            'X-Tag': tag,
            'X-Log': self.log,
            'X-Delay': str(delay),
            'X-Gate': gate,
            'Connection': 'close',
        }

    def _run(self, tag, delay, gate):
        try:
            resp = client.get(
                headers=self._headers(tag, delay, gate),
                read_timeout=READ_TIMEOUT * (2 if gate else 1),
            )
            self.results[tag] = (resp['status'], resp['body'])

        except BaseException as exc:  # noqa: BLE001
            self.results[tag] = (None, repr(exc))

    def start(self, tag, delay=0, gate=''):
        thread = threading.Thread(target=self._run, args=(tag, delay, gate))
        thread.start()
        self.threads.append(thread)

        return thread

    def start_busy(self, tag, delay=0, gate=''):
        self.start(tag, delay, gate)

        for _ in range(100):
            if tag in _lines(self.log):
                return

            time.sleep(0.05)

        assert False, f'{tag} did not start'

    def abort(self, tag):
        sock = client.get(headers=self._headers(tag, 0), no_recv=True)
        time.sleep(0.2)
        sock.shutdown(socket.SHUT_RDWR)
        sock.close()

    def check(self):
        for thread in self.threads:
            thread.join(READ_TIMEOUT + 5)

        assert not any(t.is_alive() for t in self.threads), 'a request hung'

        ran = _lines(self.log)

        for tag, (status, body) in self.results.items():
            assert (status, body) == (200, tag), f'{tag}: {status} {body}'
            assert ran.count(tag) == 1, f'{tag} ran {ran.count(tag)} times'

        assert ran.count('aborted') <= 1, 'the aborted request ran twice'


def _restart():
    assert 'success' in client.conf_get(
        '/control/applications/requeue_count/restart'
    )


def test_python_restart_queued():
    client.load('requeue_count', processes=1)

    requests = Requests()
    requests.start_busy('busy', 1.5)

    for i in range(WAITING):
        requests.start(f'w{i}')

    requests.abort('aborted')

    _restart()

    # A second restart finds the requests in the second queue.
    time.sleep(0.2)
    _restart()

    requests.check()


def test_python_restart_queued_other_process():
    """One old process still runs a request when a new process starts."""

    client.load('requeue_count', processes={"max": 2, "spare": 0})

    requests = Requests()
    gate = f'{option.temp_dir}/long.gate'

    # "long" runs until the gate opens.
    requests.start_busy('long', gate=gate)

    try:
        requests.start_busy('short', 1)

        waiting = [requests.start(f'w{i}') for i in range(WAITING)]

        time.sleep(0.2)

        _restart()

        for thread in waiting:
            thread.join(READ_TIMEOUT)

        assert not any(t.is_alive() for t in waiting), (
            'a request waited for the last old process'
        )

    finally:
        Path(gate).touch()

    requests.check()
