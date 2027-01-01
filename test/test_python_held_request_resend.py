"""A request that a process has acknowledged but not started.

The body of a request longer than "body_buffer_size" comes after the
acknowledgement of the process, and libunit holds the request until then.
The process can end meanwhile, in the handler of another request.  No code
has seen the held request, so the router sends it to another process.
"""

import os
import signal
import threading
import time
from pathlib import Path

import pytest
from conftest import option, pid_by_name

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

SIZE = 100 * 1024
READ_TIMEOUT = 15


@pytest.fixture(autouse=True)
def _setup(skip_alert):
    skip_alert(
        r'app process \d+ exited on signal 9',
        r'app process \d+ exited with code 1',
        r'process \d+ exited',
        r'sendmsg.+failed',
    )


def _request(results, tag, url, body='', headers=None):
    try:
        resp = client.post(
            url=url,
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                **(headers or {}),
            },
            body=body,
            read_timeout=READ_TIMEOUT,
        )
        results[tag] = (
            resp['status'],
            resp['body'],
            resp['headers'].get('X-Query'),
        )

    except BaseException as exc:  # noqa: BLE001
        results[tag] = (None, repr(exc), None)


@pytest.mark.skipif(option.system != 'Linux', reason='requires Linux')
@pytest.mark.parametrize('end', ['kill', 'exit'])
@pytest.mark.parametrize('timeout', [0, 10])
def test_python_held_request_resend(end, timeout):
    client.load('held_request', processes=1, limits={'timeout': timeout})

    assert client.get()['status'] == 200, 'the application runs'

    results = {}
    threads = []

    # "busy" is in the handler; the next requests wait in the shared queue.
    for tag, url, body in (
        ('busy', '/?sleep=1', ''),
        ('held', '/', 'x' * SIZE),
        ('end', f'/?end={end}', ''),
    ):
        threads.append(
            threading.Thread(target=_request, args=(results, tag, url, body))
        )
        threads[-1].start()
        time.sleep(0.3)

    for t in threads:
        t.join(READ_TIMEOUT + 5)
        assert not t.is_alive(), 'a request hangs'

    assert results['busy'][0] == 200, 'busy'
    assert results['end'][0] == 503, 'the request that ended the process'
    assert results['held'][:2] == (200, str(SIZE)), 'the held request'

    # The accounting is settled: the replacement serves, and goes idle.
    resp = client.post(body='x' * SIZE, read_timeout=READ_TIMEOUT)
    assert (resp['status'], resp['body']) == (200, str(SIZE)), 'replacement'

    for _ in range(50):
        status = client.conf_get('/status/applications/held_request')

        if status['requests']['active'] == 0:
            break

        time.sleep(0.1)

    assert status['requests']['active'] == 0, 'no request is left active'
    assert status['processes']['running'] == 1, 'one process'


@pytest.mark.skipif(option.system != 'Linux', reason='requires Linux')
def test_python_held_request_resend_memory():
    """
    The held request waits for a new process, and new requests come meanwhile.
    They must not get the shared memory of the held one.
    """
    client.load(
        'held_request', processes=1, environment={'START_DELAY': '0.5'}
    )

    assert client.get()['status'] == 200, 'the application runs'

    results = {}
    threads = []

    def request(tag, url, body=''):
        threads.append(
            threading.Thread(target=_request, args=(results, tag, url, body))
        )
        threads[-1].start()

    for tag, url, body in (
        ('busy', '/?sleep=1', ''),
        ('held', '/?held', 'x' * SIZE),
        ('end', '/?end=kill', ''),
    ):
        request(tag, url, body)
        time.sleep(0.3)

    # The process ends, and the next one is not ready yet.
    threads[2].join(READ_TIMEOUT + 5)

    for i in range(10):
        request(i, f'/?{i}')

    for t in threads:
        t.join(READ_TIMEOUT + 5)
        assert not t.is_alive(), 'a request hangs'

    assert results['end'][0] == 503, 'the request that ended the process'
    assert results['held'] == (200, str(SIZE), 'held'), 'the held request'

    for i in range(10):
        assert results[i] == (200, '0', str(i)), 'a later request'


def test_python_held_request_live_process():
    """
    The router loses the port of a live process when its prototype dies.  The
    process still runs the request that it holds, so nobody else may.
    """
    client.load('requeue_count', processes=1)

    log = f'{option.temp_dir}/held.log'
    results = {}
    threads = []

    for tag, delay, body in (
        ('busy', '1', ''),
        ('held', '0', 'x' * SIZE),
        ('last', '2', ''),
    ):
        headers = {'X-Tag': tag, 'X-Delay': delay, 'X-Log': log}

        threads.append(
            threading.Thread(
                target=_request, args=(results, tag, '/', body, headers)
            )
        )
        threads[-1].start()
        time.sleep(0.3)

    # The process has "held" now, and is in the handler of "last".
    threads[0].join(READ_TIMEOUT + 5)
    time.sleep(0.3)

    os.kill(
        int(pid_by_name('unit: "requeue_count" prototype')), signal.SIGKILL
    )

    for t in threads:
        t.join(READ_TIMEOUT + 5)
        assert not t.is_alive(), 'a request hangs'

    assert results['held'][0] == 503, 'the held request'

    # The process ends "last" and takes the held request.
    time.sleep(3)

    lines = Path(log).read_text(encoding='utf-8').split()
    assert lines.count('held') == 1, 'one run'
