"""The two deadlines on an application's answer.

"limits": {"timeout"} is an idle deadline: it starts again with each part
of the answer, so a stream that keeps sending runs as long as it likes.
"limits": {"response_timeout"} bounds the whole answer, from the moment a
process takes the request, however often it sends (nginx/unit#1626).  The
router arms one timer with the nearer of the two; see
nxt_router_app_answer_timer() in src/nxt_router.c.
"""

import time

from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()


def stream(parts, delay):
    start = time.monotonic()

    resp = client.get(
        headers={
            'Host': 'localhost',
            'X-Parts': str(parts),
            'X-Delay': str(delay),
            'Connection': 'close',
        },
        raw_resp=True,
        read_timeout=parts * delay + 5,
    )

    return resp, time.monotonic() - start


def test_python_response_timeout_idle_only():
    # Parts 1 s apart, 4 s in all, under an idle deadline of 2 s: never cut.
    client.load('stream_parts', limits={'timeout': 2})

    resp, _ = stream(5, 1)

    assert 'part0' in resp, 'first part'
    assert 'part4' in resp, 'idle deadline not reached'


def test_python_response_timeout_cuts_stream():
    # The same stream with only a 2 s bound on the whole answer.
    client.load('stream_parts', limits={'response_timeout': 2})

    resp, elapsed = stream(5, 1)

    assert 'part0' in resp, 'first part'
    assert 'part4' not in resp, 'cut by the response deadline'
    assert elapsed < 4, 'cut near the deadline'


def test_python_response_timeout_nearer_than_idle():
    # Each part re-arms the 10 s idle deadline; the 2 s bound on the whole
    # answer is nearer and must still win.
    client.load('stream_parts', limits={'timeout': 10, 'response_timeout': 2})

    resp, elapsed = stream(5, 1)

    assert 'part0' in resp, 'first part'
    assert 'part4' not in resp, 'cut by the response deadline'
    assert elapsed < 4, 'cut near the deadline'


def test_python_response_timeout_idle_nearer():
    # A stream that stalls for longer than the idle deadline is cut by it,
    # well before the bound on the whole answer.
    client.load('stream_parts', limits={'timeout': 1, 'response_timeout': 10})

    resp, elapsed = stream(3, 3)

    assert 'part0' in resp, 'first part'
    assert 'part2' not in resp, 'cut by the idle deadline'
    assert elapsed < 3, 'cut near the idle deadline'


def test_python_response_timeout_fast_answer():
    client.load('stream_parts', limits={'response_timeout': 3})

    resp, _ = stream(3, 0.1)

    assert 'part2' in resp, 'whole answer within the deadline'


def test_python_response_timeout_before_response():
    # Nothing is sent within the deadline: 503.
    client.load('stream_parts', limits={'response_timeout': 1})

    resp = client.get(
        headers={
            'Host': 'localhost',
            'X-Wait': '3',
            'X-Parts': '1',
            'Connection': 'close',
        },
        read_timeout=10,
    )

    assert resp['status'] == 503, 'answered 503'


def test_python_response_timeout_validation():
    client.load('stream_parts', limits={})

    def conf(value):
        return client.conf(
            {'response_timeout': value}, 'applications/stream_parts/limits'
        )

    assert 'error' in conf('x'), 'string'
    assert 'error' in conf(-1), 'negative'
    assert 'success' in conf(0), 'zero'
    assert 'success' in conf(5), 'seconds'
