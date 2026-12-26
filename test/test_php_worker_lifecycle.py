"""The life of a PHP worker script: errors, exits, limits and reloads.

Every application here uses "processes": {"spare": 0, "max": 1}.  A worker
process that exits while its application is removed can crash the router,
and "spare": 0 avoids that.  A test that ends a worker waits for the exit
record before it returns, so that the next test does not remove the
application under an exiting process.
"""

import json
import threading
import time
from pathlib import Path

import pytest

from unit.applications.lang.php import ApplicationPHP
from unit.control import Control
from unit.option import option

prerequisites = {'modules': {'php': 'any'}}

client = ApplicationPHP()

WORKER_DIR = 'worker_lifecycle'

BOUNDARY = 'startup-failure'

# One text field that is bigger than "memory_limit" and smaller than both
# "post_max_size" and the router limit "max_body_size" (8 MiB by default).
FIELD_SIZE = 6 * 1024 * 1024


def _load(script='index.php', worker=True, **kwargs):
    app = {
        "type": client.get_application_type(),
        "processes": kwargs.pop('processes', {"spare": 0, "max": 1}),
        "root": f'{option.test_dir}/php/{WORKER_DIR}',
        "script": script,
    }

    if worker:
        app["worker"] = True

    for attr in ('environment', 'limits', 'options'):
        if attr in kwargs:
            app[attr] = kwargs.pop(attr)

    assert not kwargs, kwargs

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/worker"}},
            "applications": {"worker": app},
        }
    ), 'load the worker application'


def _json(url='/', **kwargs):
    resp = client.get(url=url, **kwargs)
    assert resp['status'] == 200, resp
    return resp, json.loads(resp['body'])


def _processes():
    status = Control().conf_get('/status')
    return status['applications']['worker']['processes']


def _settled(timeout=5):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if _processes()['starting'] == 0:
            return True
        time.sleep(0.05)
    return False


def _header(resp, name):
    """A response header, with the name compared without regard to case."""

    for key, value in resp['headers'].items():
        if key.lower() == name.lower():
            return value

    return None


def _exited(wait_for_record, pid, code):
    return (
        wait_for_record(fr'app process {pid} exited with code {code}\b')
        is not None
    )


def test_php_worker_uncaught_exception(wait_for_record):
    admin = {
        'display_errors': '0',
        'log_errors': '1',
        'output_buffering': '4096',
    }
    _load(options={'admin': admin})

    _, first = _json()

    resp = client.get(url='/?do=exception')
    assert resp['status'] == 500, 'uncaught exception gives 500'

    _, info = _json()
    assert info['pid'] == first['pid'], 'the worker keeps running'
    assert info['count'] == 3, 'the loop continues'

    assert (
        wait_for_record(r'PHP Fatal error:  Uncaught RuntimeException: boom')
        is not None
    ), 'the exception is logged'

    _load(options={'admin': {**admin, 'display_errors': '1'}})

    resp = client.get(url='/?do=exception')
    assert resp['status'] == 200, 'display_errors on keeps the status'
    assert 'Uncaught RuntimeException: boom' in resp['body'], 'message shown'

    # The reload ended the first worker.
    assert _exited(wait_for_record, first['pid'], 0), 'first worker exited'


def test_php_worker_exception_handler_not_called(wait_for_record, findall):
    _load(
        environment={'WORKER_EXCEPTION_HANDLER': '1'},
        options={'admin': {'display_errors': '0', 'log_errors': '1'}},
    )

    resp = client.get(url='/?do=exception')
    assert resp['status'] == 500, 'uncaught exception gives 500'

    _, info = _json()
    assert info['count'] == 2, 'the loop continues'

    assert (
        wait_for_record(r'PHP Fatal error:  Uncaught RuntimeException: boom')
        is not None
    ), 'the exception is logged'
    assert findall(r'worker: exception handler ran') == [], 'no handler'


def test_php_worker_exception_in_to_string(wait_for_record):
    _load(
        limits={'requests': 3},
        options={
            'admin': {
                'display_errors': '0',
                'log_errors': '1',
                'output_buffering': '4096',
            }
        },
    )

    _, first = _json()

    resp = client.get(url='/?do=badtostring')
    assert resp['status'] == 500, 'uncaught exception gives 500'

    _, info = _json()
    assert info['pid'] == first['pid'], 'the worker keeps running'
    assert info['count'] == 3, 'the loop continues'

    assert (
        wait_for_record(
            r'Uncaught LogicException in exception handling during call '
            r'to BadToString::__toString\(\)'
        )
        is not None
    ), 'the exception of __toString() is logged'

    # The report does not change the exit status of the script.
    assert _exited(wait_for_record, first['pid'], 0), 'exit code 0'


def test_php_worker_output_handler_throws(wait_for_record):
    _load(
        options={
            'admin': {
                'display_errors': '0',
                'log_errors': '1',
                'output_buffering': '0',
            }
        }
    )

    _, first = _json()

    resp = client.get(url='/?do=obthrow&out=body')
    assert resp['status'] == 200, 'the output was sent before the exception'
    assert resp['body'] == 'body', 'the buffer is passed on'

    resp = client.get(url='/?do=obthrow')
    assert resp['status'] == 500, 'no output: uncaught exception gives 500'

    _, info = _json()
    assert info['pid'] == first['pid'], 'the worker keeps running'
    assert info['count'] == 4, 'the loop continues'

    assert (
        wait_for_record(
            r'PHP Fatal error:  Uncaught RuntimeException: from the output '
            r'handler'
        )
        is not None
    ), 'the exception is logged'


def test_php_worker_output_handler_throws_between_requests(wait_for_record):
    _load(options={'admin': {'display_errors': '0', 'log_errors': '1'}})

    _, first = _json()

    resp = client.get(url='/?do=gapthrow')
    assert resp['body'] == 'armed', 'the gap buffer is armed'

    _, info = _json()
    assert info['pid'] == first['pid'], 'the worker keeps running'
    assert info['count'] == 3, 'the loop continues'

    assert (
        wait_for_record(
            r'PHP Fatal error:  Uncaught RuntimeException: from the gap '
            r'output handler'
        )
        is not None
    ), 'the exception is logged'


def test_php_worker_fatal_error_respawns(wait_for_record):
    _load(options={'admin': {'display_errors': '0', 'memory_limit': '16M'}})

    _, first = _json()

    resp = client.get(url='/?do=oom')
    assert resp['status'] == 500, 'fatal error gives 500'

    _, info = _json()
    assert info['pid'] != first['pid'], 'a new worker serves'
    assert info['count'] == 1, 'the new worker starts from scratch'

    assert _exited(wait_for_record, first['pid'], 255), 'exit code 255'
    assert (
        wait_for_record(
            r'\[warn\] .*PHP worker script ended with status 255, '
            r'the worker exits'
        )
        is not None
    ), 'the end of the script is logged'


def test_php_worker_exit_in_handler(wait_for_record):
    _load()

    _, first = _json()

    resp = client.get(url='/?do=exit')
    assert resp['status'] == 200, 'exit() completes the response'
    assert resp['body'] == 'bye', 'exit() body'

    _, info = _json()
    assert info['pid'] != first['pid'], 'a new worker serves'

    assert _exited(wait_for_record, first['pid'], 3), 'exit code 3'


def test_php_worker_limits_requests(wait_for_record):
    _load(limits={'requests': 3})

    seq = [_json()[1] for _ in range(5)]

    assert [info['count'] for info in seq] == [1, 2, 3, 1, 2], 'counts'

    pids = [info['pid'] for info in seq]
    assert pids[0] == pids[1] == pids[2], 'one worker for three requests'
    assert pids[3] != pids[0], 'the fourth request has a new worker'

    assert (
        wait_for_record(r'worker: loop ended after 3 requests') is not None
    ), 'the loop ended'
    assert _exited(wait_for_record, pids[0], 0), 'exit code 0'


def test_php_worker_script_max_requests(wait_for_record):
    _load(environment={'WORKER_MAX': '2'})

    seq = [_json()[1] for _ in range(5)]

    assert [info['count'] for info in seq] == [1, 2, 1, 2, 1], 'counts'

    pids = [info['pid'] for info in seq]
    assert pids[0] == pids[1] != pids[2] == pids[3] != pids[4], 'pids'

    assert (
        wait_for_record(
            r'\[notice\] .*PHP worker script ended with status 0, '
            r'the worker exits'
        )
        is not None
    ), 'the end of the script is logged'
    assert _exited(wait_for_record, pids[0], 0), 'first worker exited'
    assert _exited(wait_for_record, pids[2], 0), 'second worker exited'


def test_php_worker_reconfigure_quits(wait_for_record):
    _load()

    _, first = _json()

    _load(limits={'requests': 1000})

    _, info = _json()
    assert info['pid'] != first['pid'], 'the reload replaced the worker'

    assert (
        wait_for_record(r'worker: loop ended after 1 requests') is not None
    ), 'the loop ended'
    assert _exited(wait_for_record, first['pid'], 0), 'exit code 0'


def test_php_worker_reconfigure_in_flight(wait_for_record):
    _load(options={'admin': {'max_execution_time': '30'}})

    _, first = _json()

    result = {}

    def spin():
        result['resp'] = client.get(url='/?do=spin&t=1.5')

    thread = threading.Thread(target=spin)
    thread.start()

    # The reload comes while the worker runs the request.
    assert (
        wait_for_record(r'worker: spin started') is not None
    ), 'the request is in flight'

    _load(
        limits={'requests': 1000},
        options={'admin': {'max_execution_time': '30'}},
    )

    thread.join()

    resp = result['resp']
    assert resp['status'] == 200, 'the request in flight completes'
    assert resp['body'] == 'spun', 'the request in flight body'
    assert _header(resp, 'X-Pid') == str(first['pid']), 'served by the old pid'

    _, info = _json()
    assert info['pid'] != first['pid'], 'the reload replaced the worker'

    assert (
        wait_for_record(r'worker: loop ended after 2 requests') is not None
    ), 'the loop ended after the request in flight'
    assert _exited(wait_for_record, first['pid'], 0), 'exit code 0'


def test_php_worker_max_execution_time_rearmed(wait_for_record):
    _load(
        options={
            'admin': {
                'max_execution_time': '1',
                'display_errors': '0',
                'log_errors': '1',
            }
        }
    )

    pids = []

    # Up to 2.0 s of CPU in total: only a timer that is armed again for
    # each request lets all of them pass a limit of 1 s.  The timer of a
    # non-thread-safe PHP on Linux counts CPU time, so the spin counts CPU
    # time too: on a busy host a wall-clock spin gets less.  A thread-safe
    # PHP counts wall-clock time, hence the cap of 0.6 s.
    for _ in range(5):
        resp = client.get(url='/?do=cpu&t=0.4&wall=0.6')
        assert resp['status'] == 200, 'each request has its own budget'
        pids.append(_header(resp, 'X-Pid'))

    assert len(set(pids)) == 1, 'one worker'

    resp = client.get(url='/?do=cpu&t=3', read_timeout=60)
    assert resp['status'] == 500, 'a request over the limit gives 500'

    _, info = _json()
    assert str(info['pid']) != pids[0], 'a new worker serves'

    assert (
        wait_for_record(r'Maximum execution time of 1 second exceeded')
        is not None
    ), 'the timeout is logged'
    assert _exited(wait_for_record, pids[0], 255), 'exit code 255'


def test_php_worker_request_before_ready():
    _load(environment={'WORKER_BOOT_SLEEP': '1000000'})

    start = time.time()
    _, info = _json()
    elapsed = time.time() - start

    assert info['count'] == 1, 'the request waited for the loop'
    assert elapsed >= 0.8, 'the request waited for the bootstrap'


def test_php_worker_script_without_loop(skip_alert, wait_for_record):
    skip_alert(r'ended without a call to unit_handle_request')

    _load(script='noop.php', limits={'timeout': 1})

    resp = client.get(read_timeout=5)
    assert resp['status'] == 503, 'no worker serves the request'

    assert (
        wait_for_record(
            r'\[alert\] .*PHP worker script ".*noop\.php" ended without a '
            r'call to unit_handle_request\(\), the worker exits'
        )
        is not None
    ), 'the script without a loop is reported'
    assert (
        wait_for_record(r'app process \d+ exited with code 1\b') is not None
    ), 'exit code 1'

    assert _settled(), 'no process start is pending'


def test_php_worker_noncallable(wait_for_record):
    _load(script='noncallable.php')

    resp = client.get()
    assert resp['status'] == 200, 'the loop serves'
    assert resp['body'] == 'ok', 'the loop body'

    assert (
        wait_for_record(r'worker: TypeError') is not None
    ), 'a non-callable argument throws TypeError'


def test_php_worker_other_target_500(skip_alert, findall):
    skip_alert(r'is not served')

    root = f'{option.test_dir}/php/{WORKER_DIR}'

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "match": {"uri": "/classic*"},
                    "action": {"pass": "applications/worker/classic"},
                },
                {"action": {"pass": "applications/worker/app"}},
            ],
            "applications": {
                "worker": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0, "max": 1},
                    "targets": {
                        "classic": {
                            "root": f'{root}/classic',
                            "script": "index.php",
                        },
                        "app": {
                            "root": root,
                            "script": "index.php",
                            "worker": True,
                        },
                    },
                }
            },
        }
    ), 'load the worker application'

    _, first = _json()

    for _ in range(2):
        resp = client.get(url='/classic')
        assert resp['status'] == 500, 'the classic target gives 500'
        assert resp['body'] == '', 'the classic target body'

    _, info = _json()
    assert info['pid'] == first['pid'], 'the worker keeps running'
    assert info['count'] == 2, 'the classic requests are not handled'

    alerts = findall(
        r'\[alert\] .*PHP target \d+ is not served: '
        r'the application runs a worker target'
    )
    assert len(alerts) == 1, 'one alert per process'


def test_php_worker_beside_classic():
    """A worker and a classic application on one listener, as in the docs."""

    root = f'{option.test_dir}/php/{WORKER_DIR}'

    def app(**kwargs):
        return {
            "type": client.get_application_type(),
            "processes": {"spare": 0, "max": 1},
            **kwargs,
        }

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "match": {"uri": "/classic"},
                    "action": {"pass": "applications/classic"},
                },
                {"action": {"pass": "applications/worker"}},
            ],
            "applications": {
                "worker": app(root=root, script="index.php", worker=True),
                "classic": app(root=f'{root}/classic', script="count.php"),
            },
        }
    ), 'load both applications'

    def get(url):
        resp = client.get(url=url)
        assert resp['status'] == 200, resp
        return _header(resp, 'X-Pid'), _header(resp, 'X-Count')

    pid, count = get('/')
    assert count == '1', 'worker: first request'
    assert get('/classic')[1] == '1', 'classic: first request'
    assert get('/') == (pid, '2'), 'worker: keeps its state'
    assert get('/classic')[1] == '1', 'classic: starts again'

    assert 'success' in Control().conf_get(
        '/control/applications/worker/restart'
    ), 'restart the worker application'

    new_pid, count = get('/')
    assert new_pid != pid, 'a new worker process'
    assert count == '1', 'worker: state is gone after the restart'
    assert get('/classic')[1] == '1', 'classic: still served'


def test_php_worker_ignored_false(wait_for_record):
    _load(script='ignore_false.php')

    resp = client.get()
    assert resp['status'] == 200, 'the loop serves'
    pid = resp['body']

    assert 'success' in client.conf({"listeners": {}, "applications": {}})

    assert (
        wait_for_record(
            r'\[warn\] .*unit_handle_request\(\) called again after it '
            r'returned false, the script ends'
        )
        is not None
    ), 'the second call is reported'
    assert (
        wait_for_record(r'worker: ignore_false shutdown ran') is not None
    ), 'the script ends as exit() ends it'
    assert _exited(wait_for_record, pid, 0), 'exit code 0'


def test_php_worker_gap_is_safe(wait_for_record):
    _load(environment={'WORKER_GAP': '1'})

    pids = []

    for _ in range(3):
        resp, info = _json()
        assert _header(resp, 'X-Gap') is None, 'gap header is dropped'
        assert 'gap output' not in resp['body'], 'gap output is dropped'
        pids.append(info['pid'])

    assert len(set(pids)) == 1, 'one worker'

    assert (
        wait_for_record(r'worker: gap ran, method=GET') is not None
    ), 'the gap ran'


def test_php_worker_shutdown_function_at_script_end(wait_for_record, findall):
    _load(limits={'requests': 2})

    resp = client.get(url='/?do=shutdown')
    assert resp['status'] == 200, 'shutdown function registered'
    assert resp['body'] == 'registered', 'shutdown body'
    pid = _header(resp, 'X-Pid')

    assert findall(r'worker: shutdown function ran') == [], 'not per request'

    _json()

    assert (
        wait_for_record(r'worker: shutdown function ran') is not None
    ), 'the shutdown function ran at the script end'
    assert _exited(wait_for_record, pid, 0), 'exit code 0'
    assert len(findall(r'worker: shutdown function ran')) == 1, 'ran once'


def test_php_worker_shutdown_call_after_fatal(wait_for_record):
    # Without the end of the script known, the call in the shutdown function
    # waited for ever and kept every request; "timeout" bounds the wait.
    _load(
        environment={'WORKER_SHUTDOWN_CALL': '1'},
        limits={'timeout': 3},
        options={'admin': {'display_errors': '0', 'memory_limit': '16M'}},
    )

    _, first = _json()

    resp = client.get(url='/?do=obfatal')
    assert resp['status'] == 500, 'fatal error in the output handler'

    assert (
        wait_for_record(r'worker: shutdown call returned false') is not None
    ), 'the call after the end of the script returns false'
    assert _exited(wait_for_record, first['pid'], 255), 'exit code 255'

    _, info = _json()
    assert info['pid'] != first['pid'], 'a new worker serves'
    assert info['count'] == 1, 'the new worker starts from scratch'


def post_oversized_form():
    """POST a multipart body that runs PHP out of memory during startup."""

    body = (
        f'--{BOUNDARY}\r\n'
        'Content-Disposition: form-data; name="field"\r\n'
        '\r\n'
        f'{"a" * FIELD_SIZE}\r\n'
        f'--{BOUNDARY}--\r\n'
    )

    return client.post(
        headers={
            'Host': 'localhost',
            'Content-Type': f'multipart/form-data; boundary={BOUNDARY}',
            'Connection': 'close',
        },
        body=body,
    )


def test_php_worker_request_startup_failure(
    skip_alert, wait_for_record, findall
):
    skip_alert(r'PHP worker request startup failed')

    _load(options={'admin': {'memory_limit': '4M', 'post_max_size': '8M'}})

    _, first = _json()

    statuses = [post_oversized_form()['status'] for _ in range(3)]

    if 503 not in statuses:
        # This PHP handled the memory error without failing the request
        # startup, so there is no failed startup for the worker to exit on.
        pytest.skip('this PHP does not fail the request startup')

    _, info = _json()
    assert info['pid'] != first['pid'], 'worker was replaced'

    logged = wait_for_record(
        r'\[alert\] .*PHP worker request startup failed, the worker exits'
    )

    hard = findall(fr'app process {first["pid"]} exited with code 137\b')

    if logged is None and hard:
        # From PHP 8.2.35 on, an allocation past the hard memory limit
        # (200 % of memory_limit by default) ends the process with
        # _exit(137) inside the startup, before the module can log.
        pytest.skip('this PHP reached its hard memory limit')

    if logged is None and first['version'] < 80200:
        # The source backports for 8.1 end the process inside the startup,
        # before the module can log.
        pytest.skip('this PHP ends the process itself on a memory error')

    assert logged is not None, 'the failed startup is logged'
    assert _exited(wait_for_record, first['pid'], 1), 'exit code 1'


def _many_args():
    """A query with more arguments than the default "max_input_vars"."""

    return '/?' + '&'.join(f'{i}=1' for i in range(1001))


def _post_over_limit():
    """A form body over the "post_max_size" of 1K that the tests set."""

    return client.post(
        headers={
            'Host': 'localhost',
            'Content-Type': 'application/x-www-form-urlencoded',
            'Connection': 'close',
        },
        body=f'x={"y" * 2048}',
    )


def test_php_worker_error_handler_throws_at_startup(wait_for_record):
    _load(
        environment={'WORKER_ERROR_HANDLER': 'throw'},
        options={
            'admin': {
                'display_errors': '0',
                'log_errors': '1',
                'post_max_size': '1K',
            }
        },
    )

    _, first = _json()

    # The handler is not called for a diagnostic of the request startup.
    _, info = _json(_many_args())
    assert info['pid'] == first['pid'], 'too many input variables'
    assert info['count'] == 2, 'too many input variables count'

    assert (
        wait_for_record(r'Input variables exceeded 1000') is not None
    ), 'the startup warning is logged'

    resp = _post_over_limit()
    assert resp['status'] == 200, 'body over post_max_size'
    info = json.loads(resp['body'])
    assert info['pid'] == first['pid'], 'body over post_max_size pid'

    assert (
        wait_for_record(r'POST Content-Length of \d+ bytes exceeds')
        is not None
    ), 'the post_max_size warning is logged'

    # The handler is back for the callable.
    resp = client.get(url='/?do=warn')
    assert resp['status'] == 500, 'the handler threw in the callable'

    assert (
        wait_for_record(r'Uncaught ErrorException: from the callable')
        is not None
    ), 'the exception of the handler is logged'

    _, info = _json()
    assert info['pid'] == first['pid'], 'the worker keeps running'
    assert info['count'] == 5, 'count'


def test_php_worker_error_handler_echoes_at_startup():
    _load(
        environment={'WORKER_ERROR_HANDLER': 'echo'},
        options={'admin': {'post_max_size': '1K'}},
    )

    _, first = _json()

    # The body is the JSON of the callable and nothing else.
    _, info = _json(_many_args())
    assert info['pid'] == first['pid'], 'too many input variables'

    resp = _post_over_limit()
    assert resp['status'] == 200, 'body over post_max_size'
    assert json.loads(resp['body'])['pid'] == first['pid'], 'post pid'

    resp = client.get(url='/?do=warn')
    assert resp['status'] == 200, 'warn status'
    assert (
        resp['body'] == 'error handler: from the callable;warned'
    ), 'the handler is back for the callable'


def test_php_worker_limits_timeout(wait_for_record):
    _load(
        limits={'timeout': 1},
        options={'admin': {'max_execution_time': '30'}},
    )

    _, first = _json()

    resp = client.get(url='/?do=spin&t=2')
    assert resp['status'] == 503, 'the router times out'

    # A request sent while the worker still spins would wait in the queue
    # for longer than "timeout" too.
    assert (
        wait_for_record(r'worker: spin ended') is not None
    ), 'the spin ends'

    _, info = _json()
    assert info['pid'] == first['pid'], 'the worker keeps running'
    assert info['count'] == 3, 'the spin request was handled'


def test_php_worker_memory_stable():
    _load()

    mem = {}

    for i in range(1, 201):
        resp = client.post(
            headers={
                'Host': 'localhost',
                'Content-Type': 'application/x-www-form-urlencoded',
                'Cookie': f'c={i}',
                'Connection': 'close',
            },
            body=f'x={"y" * 4998}',
        )
        assert resp['status'] == 200, resp
        mem[i] = json.loads(resp['body'])['mem']

    assert mem[200] - mem[50] < 16384, 'memory does not grow per request'


def test_php_worker_concurrent_start():
    _load(environment={'WORKER_BOOT_SLEEP': '1500000'})

    results = []
    lock = threading.Lock()

    def request():
        resp = client.get()
        with lock:
            results.append(resp)

    threads = [threading.Thread(target=request) for _ in range(24)]

    for thread in threads:
        thread.start()

    for thread in threads:
        thread.join()

    assert [resp['status'] for resp in results] == [200] * 24, 'all served'

    counts = {_header(resp, 'X-Count') for resp in results}
    assert counts == {str(i) for i in range(1, 25)}, 'each handled once'

    pids = {_header(resp, 'X-Pid') for resp in results}
    assert len(pids) == 1, 'one worker'


def test_php_worker_opcache_restart(wait_for_record):
    """OPcache restarts only when no process is inside a PHP request."""

    _load(options={'admin': {'opcache.enable': '1'}})

    _, first = _json('/?do=opcache')

    if not first['enabled']:
        pytest.skip('requires OPcache')

    if first['php'] < 80400:
        pytest.skip('requires PHP 8.4 or later')

    _, reset = _json('/?do=opcache&reset=1')
    assert reset['pid'] == first['pid'], 'the request itself is served'

    assert _exited(wait_for_record, first['pid'], 0), 'the worker leaves'

    _, second = _json('/?do=opcache')
    assert second['pid'] != first['pid'], 'new process'
    assert second['pending'] is False, 'the restart is done'
    assert second['restarts'] == first['restarts'] + 1, 'one restart'

    _, third = _json('/?do=opcache')
    assert third['pid'] == second['pid'], 'the new process stays'


def _posts_under(url, seconds=2, pause=0.2):
    """Statuses of POST requests with a big body while "url" is requested.

    A big body reaches the process after the request, and the process can
    serve another request in between.
    """

    stop = time.time() + seconds
    statuses = []

    def post():
        while time.time() < stop:
            resp = client.post(url='/', body='x' * 100000)
            statuses.append(resp.get('status'))

    def get():
        while time.time() < stop:
            client.get(url='/')

    threads = [threading.Thread(target=post) for _ in range(8)]
    threads += [threading.Thread(target=get) for _ in range(4)]

    for thread in threads:
        thread.start()

    while time.time() < stop:
        client.get(url=url)
        time.sleep(pause)

    for thread in threads:
        thread.join()

    assert statuses.count(200) > 50, 'requests are served'

    return statuses


def test_php_worker_opcache_restart_keeps_bodies():
    """A worker that leaves for OPcache serves the requests that it has."""

    _load(
        processes=2,
        options={'admin': {'opcache.enable': '1'}},
    )

    _, first = _json('/?do=opcache')

    if not first['enabled'] or first['php'] < 80400:
        pytest.skip('requires OPcache and PHP 8.4 or later')

    statuses = _posts_under('/?do=opcache&reset=1')

    assert statuses.count(503) == 0, 'no request is dropped'


@pytest.mark.parametrize(
    'url, environment',
    [
        ('/?do=exit', {}),
        ('/?do=oom', {}),
        ('/', {'WORKER_MAX': '20'}),
    ],
    ids=['exit', 'fatal', 'break'],
)
def test_php_worker_end_keeps_bodies(skip_alert, url, environment):
    """A script that ends by itself runs again for the requests it has."""

    skip_alert(r'sendmsg.+failed')

    _load(
        processes=2,
        environment=environment,
        options={'admin': {'memory_limit': '64M'}},
    )

    statuses = _posts_under(url, seconds=3, pause=0.05)

    assert statuses.count(503) == 0, 'no request is dropped'


def test_php_worker_end_boot_fails(skip_alert, wait_for_record, temp_dir):
    """A script that cannot boot again does not run in a circle."""

    skip_alert(r'sendmsg.+failed', r'without a call')

    Path(temp_dir).chmod(0o777)

    _load(
        processes=2,
        environment={'WORKER_MAX': '20', 'WORKER_BOOT_ONCE': temp_dir},
    )

    _posts_under('/', seconds=3)

    # An unanswered request would be an alert of the router after 5 seconds.
    time.sleep(6)

    assert wait_for_record(r'it runs again') is not None, 'second run'
    assert wait_for_record(r'without a call') is not None, 'it fails'
