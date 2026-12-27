import errno
import os
import pwd
import re
import shutil
import subprocess
import time

import pytest
from unit.applications.lang.wasm_component import ApplicationWasmComponent
from unit.log import Log
from unit.option import option

prerequisites = {
    'modules': {'wasm-wasi-component': 'any'},
    'features': {'cargo_component': True},
}

client = ApplicationWasmComponent()


def test_wasm_component():
    client.load('hello_world')

    req = client.get()

    assert client.get()['status'] == 200
    assert req['body'] == 'Hello'


def test_wasm_component_access_empty(findall):
    # "access" without "filesystem" gives no directories.
    client.load('hello_world', access={})

    resp = client.get()
    assert resp['status'] == 200, 'status'
    assert resp['body'] == 'Hello', 'body'

    assert findall(r'exited on signal') == [], 'no crash'


def test_wasm_component_cstring_nul():
    # "component" is consumed as a NUL-terminated C-string path; an embedded
    # NUL (survives JSON parsing) or an empty value must be rejected at
    # validation.  "spare": 0 exercises validation without spawning.
    def conf_component(value):
        return client.conf(
            {
                "app": {
                    "type": "wasm-wasi-component",
                    "processes": {"spare": 0},
                    "component": value,
                }
            },
            'applications',
        )

    resp = conf_component("/x\0y.wasm")
    assert 'null character' in resp.get('detail', ''), 'nul'

    resp = conf_component("")
    assert 'must not be empty' in resp.get('detail', ''), 'empty'


def test_wasm_component_execution_timeout_invalid():
    # "execution_timeout" is seconds and reaches the module as a 32-bit
    # millisecond value, so both ends are bounded at validation.
    def conf_timeout(value):
        return client.conf(
            {
                "app": {
                    "type": "wasm-wasi-component",
                    "processes": {"spare": 0},
                    "component": "/app.wasm",
                    "execution_timeout": value,
                }
            },
            'applications',
        )

    resp = conf_timeout(-1)
    assert 'must not be negative' in resp.get('detail', ''), 'negative'

    resp = conf_timeout(2147483 + 1)
    assert 'must not exceed' in resp.get('detail', ''), 'too large'

    assert 'success' in conf_timeout(2147483), 'largest'
    assert 'success' in conf_timeout(0), 'unbounded'


def test_wasm_component_obs_text():
    client.load('hello_world')

    # Non-UTF-8 / obs-text bytes in target must be lossily replaced with U+FFFD
    # rather than panicking/aborting the wasm worker.
    resp = client.http(
        b'GET /caf\xff\xfe HTTP/1.1\r\n'
        b'Host: localhost\r\n'
        b'Connection: close\r\n\r\n',
        raw=True,
    )
    assert resp['status'] == 200
    assert resp['body'] == 'Hello'

    # Non-UTF-8 / obs-text bytes in headers must also not crash the wasm worker.
    resp = client.http(
        b'GET / HTTP/1.1\r\n'
        b'Host: localhost\r\n'
        b'Custom: caf\xff\xfe\r\n'
        b'Connection: close\r\n\r\n',
        raw=True,
    )
    assert resp['status'] == 200
    assert resp['body'] == 'Hello'


def test_wasm_component_unrepresentable_request():
    client.load('hello_world')

    # Unit forwards bytes that the Rust "http" crate will not put in a URI:
    # obs-text in Host, and "<" or a control byte in the target.  Building the
    # request then fails, and that error must fail this request alone.  The
    # worker used to abort on it (SIGABRT), which conftest's Log.check_alerts()
    # would also catch on teardown.
    for req in (
        b'GET / HTTP/1.1\r\nHost: caf\xff\r\nConnection: close\r\n\r\n',
        b'GET /a<b HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
    ):
        assert client.http(req, raw=True)['status'] == 400, req

    # The worker is still alive and serving after both.
    assert client.get()['status'] == 200


def test_wasm_component_request_body():
    client.load('hello_world')

    # Exercises the request_read() loop.  A body larger than one read keeps
    # the loop going, and the component must still answer rather than spin or
    # read past the buffer.
    for size in (1, 8192, 128 * 1024):
        resp = client.post(body='x' * size)
        assert resp['status'] == 200, size
        assert resp['body'] == 'Hello', size


def test_wasm_component_execution_timeout():
    # "spin_loop" never yields and never answers.  A guest only yields at an
    # async wasi import, so without a deadline it stays inside a single
    # call_handle() poll forever, holding its store and a runtime thread.
    # "execution_timeout" arms the wasmtime epoch deadline that stops it.
    client.load('spin_loop', execution_timeout=1)

    assert client.get()['status'] == 500, 'preempted'

    # The worker survived the trap and serves the next request, which the
    # deadline stops the same way.  A trap is an ordinary Err out of
    # call_handle(), not a panic -- under `panic = 'abort'` a panic would
    # take the worker with it.
    #
    # Time this one, not the first: "spare" is 0, so the first request pays
    # for starting the process and compiling the component, which would let
    # a deadline that fired at 100 ms still clear the lower bound.
    start = time.time()
    assert client.get()['status'] == 500, 'worker alive'
    elapsed = time.time() - start

    # Not cut short of the configured timeout, and not far past it.  The
    # deadline is 1 s plus at most two 100 ms ticks; the rest of the margin
    # is the request itself.
    assert elapsed >= 1, elapsed
    assert elapsed < 5, elapsed

    # Assert the mechanism, not just the status: a guest that trapped for its
    # own reasons would answer 500 through the same path.  The epoch deadline
    # renders as an "interrupt" trap.
    assert Log.findall(r'wasm trap: interrupt') != [], 'stopped by the deadline'

    assert Log.findall(r'signal 6') == [], 'no abort'
    assert Log.findall(r'panicked at') == [], 'no panic'


def test_wasm_component_execution_timeout_body(skip_fds_check):
    # A request with a body still gets its full deadline.  The deadline is
    # armed inside the guest task rather than beside Store::new(), so the
    # body read no longer comes out of the guest's budget.
    #
    # This pins the property, not the regression: the smallest configurable
    # timeout is one second and the router hands the module a body that is
    # already complete, so reading a few megabytes costs milliseconds and
    # this passes under the old arming too.  Catching that directly would
    # need a body large enough to take about a second to read.
    skip_fds_check(router=True)

    client.load('spin_loop', execution_timeout=1)

    start = time.time()
    assert client.post(body='x' * (4 * 1024 * 1024))['status'] == 500, 'preempted'
    elapsed = time.time() - start

    # The guest still gets its full second after the body has been read.
    assert elapsed >= 1, elapsed

    assert Log.findall(r'signal 6') == [], 'no abort'



def _reap_spinning(app):
    """Kill a wasm worker that will not stop on its own.

    Without a deadline the guest never yields, so nothing in Unit can reclaim
    the worker: the router answers the client and unlinks the rpc data, but
    the process keeps running.  Reap it here so it does not outlive the test
    -- the same shape as test_app_start_timeout.py's _reap_stuck().
    """

    out = subprocess.run(
        ['ps', '-eo', 'pid,args'], capture_output=True, text=True, check=False
    ).stdout

    for line in out.splitlines():
        if f'unit: "{app}" application' in line:
            subprocess.run(
                ['kill', '-9', line.split()[0]], check=False
            )


def test_wasm_component_execution_timeout_absent(skip_alert, skip_fds_check):
    # The control for test_wasm_component_execution_timeout: the same guest
    # with no deadline is never stopped.  "limits": {"timeout"} bounds what
    # the CLIENT waits for -- the router answers 503 and unlinks the request
    # -- but it does not reach the application, so the worker spins on and
    # this test reaps it.
    #
    # That difference is the point: 503-from-the-router is not
    # 500-from-the-deadline, and "execution_timeout" is not a request timeout.
    skip_alert(r'exited on signal')
    skip_fds_check(router=True)

    try:
        client.load('spin_loop', limits={"timeout": 3})

        start = time.time()
        assert client.get(read_timeout=30)['status'] == 503, 'router gave up'
        elapsed = time.time() - start

        assert elapsed >= 3, elapsed

        assert Log.findall(r'wasm trap: interrupt') == [], 'no deadline fired'

    finally:
        _reap_spinning('spin_loop')


def test_wasm_component_execution_timeout_unreached():
    # A deadline a normal guest never approaches stays out of the way.  The
    # extra tick in the tick computation is there so a request is never cut
    # short of its timeout; this is the other half of that -- arming the
    # deadline must not cost a request that answers immediately.
    client.load('hello_world', execution_timeout=1)

    resp = client.get()

    assert resp['status'] == 200, 'answered'
    assert resp['body'] == 'Hello', 'body'

    # And again on a warm worker, where the store is armed per request.
    assert client.get()['status'] == 200, 'warm'


def test_wasm_component_limits_requests():
    # The worker quits after "requests" requests.  The last request ends on
    # a Tokio thread, which must not leave the worker in place.  With a fixed
    # number of processes nothing else ever wakes it.
    client.load('hello_world', limits={"requests": 2})
    assert 'success' in client.conf('1', 'applications/hello_world/processes')

    for _ in range(6):
        assert client.get(read_timeout=5)['status'] == 200


def test_wasm_component_large_response():
    # A body larger than the shared memory is sent in parts, as the router
    # frees it, and arrives whole.
    client.load('large_response', limits={'shm': 10485760})

    size = 32 * 1024 * 1024

    for _ in range(3):
        resp = client.get(
            url=f'/?{size}', read_buffer_size=1024 * 1024, read_timeout=10
        )

        assert resp['status'] == 200, 'status'
        # Not compared in the assert: a diff of 32 MiB takes too long.
        complete = resp['body'] == 'x' * size
        assert complete, 'body'


COMPILED = r'(\d+)#\d+ wasm component compiled'


def component_conf(script='hello_world', **kwargs):
    """Build the component; return its file and an application that runs it."""

    client.prepare_env(script)

    component = (
        f'{option.temp_dir}/wasm_component/{script}/target/'
        'wasm32-wasip1/release/test_wasi_component.wasm'
    )

    return component, {
        "type": "wasm-wasi-component",
        "processes": 2,
        "component": component,
        **kwargs,
    }


def load_app(app, **others):
    return client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/app"}},
            "applications": {"app": app, **others},
        }
    )


def replace_file(path, data):
    with open(f'{path}.new', 'wb') as f:
        f.write(data)

    os.chmod(f'{path}.new', 0o644)
    os.rename(f'{path}.new', path)


def app_workers():
    out = subprocess.run(
        ['ps', '-eo', 'pid,args'], capture_output=True, text=True, check=True
    ).stdout

    return [
        int(line.split()[0])
        for line in out.splitlines()
        if 'unit: "app" application' in line
    ]


def test_wasm_component_compile_once(findall):
    # The prototype compiles; its workers share the code.
    _, app = component_conf()
    assert 'success' in load_app(app)

    for _ in range(4):
        assert client.get()['body'] == 'Hello'

    pids = findall(COMPILED)
    assert len(pids) == 1, 'one compile'

    if os.path.isdir(f'/proc/{pids[0]}/task'):
        assert len(os.listdir(f'/proc/{pids[0]}/task')) == 1, 'no threads left'

    assert 'success' in client.conf_get(
        '/control/applications/app/restart'
    ), 'restart'

    for _ in range(4):
        assert client.get()['body'] == 'Hello'

    assert len(findall(COMPILED)) == 2, 'new prototype'


def test_wasm_component_worker_killed(findall, skip_alert):
    # A worker that replaces a dead one gets the compiled code too.
    skip_alert(r'exited on signal 9')

    _, app = component_conf(processes=1)
    assert 'success' in load_app(app)

    (pid,) = app_workers()
    os.kill(pid, 9)

    for _ in range(50):
        if app_workers() not in ([], [pid]):
            break
        time.sleep(0.1)

    assert client.get()['body'] == 'Hello'
    assert len(findall(COMPILED)) == 1, 'one compile'


def test_wasm_component_file_replaced(findall, skip_alert):
    # A new worker runs the file that is on the disk now, without a restart
    # of the application.
    skip_alert(r'failed to create initial state', r'failed to start')

    component, app = component_conf(
        processes={"max": 1, "spare": 0, "idle_timeout": 1}
    )
    with open(component, 'rb') as f:
        good = f.read()

    assert 'success' in load_app(app)
    assert client.get()['body'] == 'Hello'

    def wait_idle():
        for _ in range(100):
            if app_workers() == []:
                return
            time.sleep(0.1)
        pytest.fail('the worker did not exit')

    wait_idle()
    replace_file(component, b'not a component')
    assert client.get()['status'] == 503, 'broken file is used'

    replace_file(component, good)
    assert client.get()['body'] == 'Hello', 'good file is used'
    assert len(set(findall(COMPILED))) == 2, 'prototype and new worker'


def test_wasm_component_broken_lazy(findall, skip_alert):
    # A broken component without spare processes fails its own requests only.
    skip_alert(r'failed to create initial state', r'failed to start')

    component, app = component_conf()
    broken = f'{os.path.dirname(component)}/broken.wasm'
    replace_file(broken, b'not a component')

    assert 'success' in load_app(
        app,
        broken={**app, "component": broken, "processes": {"spare": 0}},
    )
    assert 'success' in client.conf(
        {"pass": "applications/broken"}, 'listeners/*:8081'
    )

    assert client.get(port=8081)['status'] == 503, 'broken'
    assert client.get()['body'] == 'Hello', 'other application'
    assert findall(r'each worker compiles') != [], 'the reason is logged'


def test_wasm_component_compile_as_user(require, findall, skip_alert):
    # The prototype compiles after it switches to the user of the application.
    require({'privileged_user': True})

    try:
        pwd.getpwnam('nobody')
    except KeyError:
        pytest.skip('no user "nobody"')

    skip_alert(r'failed to create initial state', r'failed to apply new conf')

    component, app = component_conf(user='nobody')

    os.chown(component, 0, 0)
    os.chmod(component, 0o600)

    assert 'error' in load_app(app), 'not readable by the user'
    assert (
        findall(r'each worker compiles.*Permission denied') != []
    ), 'refused by file mode in the prototype'
    assert findall(COMPILED) == [], 'not compiled as root'


def test_wasm_component_compile_relative(findall):
    # The path is relative to "working_directory" also in the prototype.
    component, app = component_conf()
    app['working_directory'] = os.path.dirname(component)
    app['component'] = os.path.basename(component)

    assert 'success' in load_app(app)
    assert client.get()['body'] == 'Hello'
    assert len(findall(COMPILED)) == 1, 'one compile'


def test_wasm_component_compile_rootfs(require, findall, temp_dir):
    # The path is inside "rootfs" also in the prototype.
    require({'privileged_user': True})

    component, app = component_conf()
    shutil.copy(component, f'{temp_dir}/app.wasm')
    os.chmod(f'{temp_dir}/app.wasm', 0o644)
    app['component'] = '/app.wasm'
    app['isolation'] = {'rootfs': temp_dir}

    assert 'success' in load_app(app)
    assert client.get()['body'] == 'Hello'
    assert len(findall(COMPILED)) == 1, 'one compile'


def test_wasm_component_fifo(findall, skip_alert):
    # The prototype must not wait for the file: it could do nothing else then.
    skip_alert(r'failed to')

    component, app = component_conf(processes={"spare": 0})
    app['component'] = f'{os.path.dirname(component)}/fifo.wasm'
    os.mkfifo(app['component'])
    os.chmod(app['component'], 0o644)

    assert 'success' in load_app(app)
    client.get(no_recv=True)

    def workers():
        ps = subprocess.check_output(['ps', '-eo', 'args'], text=True)
        return len(re.findall(r'^unit: "app" application', ps, re.M))

    for _ in range(100):
        if workers() == 1:
            break
        time.sleep(0.1)

    count = workers()

    # Let the reader go before the checks: a process that waits cannot quit.
    # Without O_NONBLOCK the test would wait for a reader that never comes.
    for _ in range(100):
        try:
            os.close(os.open(app['component'], os.O_WRONLY | os.O_NONBLOCK))
            break
        except OSError as e:
            if e.errno != errno.ENXIO:
                raise
            time.sleep(0.1)
    else:
        pytest.fail('no process reads the FIFO')

    assert count == 1, 'the prototype started a worker'
    assert findall(r'not a regular file') != [], 'the reason is logged'


def test_wasm_component_start_timeout(findall):
    # Only a worker can be killed after "start_timeout", so with this option
    # the prototype does not compile.
    _, app = component_conf(processes=2, limits={"start_timeout": 60})

    assert 'success' in load_app(app)
    assert client.get()['body'] == 'Hello'
    assert len(findall(COMPILED)) == 2, 'each worker compiles'
    assert findall(r'each process prepares') != [], 'the reason is logged'
