"""The receiver of a message with a descriptor has no free one.  The control
API must answer with an error, and work after the shortage."""

import contextlib
import json
import os
import re
import resource
import select
import signal
import socket
import subprocess
import time
from pathlib import Path

import pytest

from unit.control import Control
from unit.http import HTTP1
from unit.option import option
from unit.unitd import Unitd
from unit.utils import waitforfiles

if option.system != 'Linux':
    pytest.skip('requires prlimit()', allow_module_level=True)

client = Control()
http = HTTP1()


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def put(unitd, *addrs, **kwargs):
    conf = {
        "listeners": {addr: {"pass": "routes"} for addr in addrs},
        "routes": [{"action": {"return": 204}}],
    }

    return client.put(
        url='/config',
        sock_type='unix',
        addr=unitd.control,
        body=json.dumps(conf),
        **kwargs,
    )


def start(unitd):
    Path(unitd.state).mkdir()

    # prlimit() needs a router that runs as the user of the test.
    args = ()

    if os.geteuid() == 0:
        args = ('--user', 'root', '--group', 'root')

    unitd.start(*args)
    assert waitforfiles(unitd.control), unitd.read_log()
    assert 'success' in put(unitd, f'unix:{unitd.listener}')['body']

    out = subprocess.check_output(
        ['ps', '-o', 'pid=,args=', '--ppid', str(unitd.process.pid)], text=True
    )

    return next(
        int(line.split()[0]) for line in out.splitlines() if 'router' in line
    )


class NoFreeDescriptor:
    """Leaves a process only the given number of free descriptors."""

    def __init__(self, pid, spare=0):
        self.pid = pid
        self.spare = spare
        self.limits = resource.prlimit(pid, resource.RLIMIT_NOFILE)

    def __enter__(self):
        used = {int(fd) for fd in os.listdir(f'/proc/{self.pid}/fd')}
        free = [
            fd for fd in range(len(used) + self.spare + 1) if fd not in used
        ]

        resource.prlimit(
            self.pid,
            resource.RLIMIT_NOFILE,
            (free[self.spare], self.limits[1]),
        )

    def __exit__(self, *args):
        resource.prlimit(self.pid, resource.RLIMIT_NOFILE, self.limits)


def check_after(unitd):
    """The next configuration is applied, with the same new listener."""

    addr = f'{unitd.dir}/new.sock'

    body = put(unitd, f'unix:{unitd.listener}', f'unix:{addr}')['body']

    assert 'success' in body, unitd.read_log()
    assert unitd.get()['status'] == 204
    assert unitd.get(addr=addr)['status'] == 204


def test_port_truncated_conf(unitd):
    """The descriptor of the configuration, from the controller."""

    router = start(unitd)

    with NoFreeDescriptor(router):
        resp = put(unitd, f'unix:{unitd.listener}', read_timeout=5)

    assert resp['status'] == 500, 'refused'
    assert 'control data truncated on message' in unitd.read_log()

    check_after(unitd)


def test_port_truncated_listener(unitd):
    """The descriptor of a new listener, from main."""

    router = start(unitd)
    main = unitd.process.pid
    new = Path(f'{unitd.dir}/new.sock')

    # The configuration reaches the router, and main does not answer it yet.
    os.kill(main, signal.SIGSTOP)

    try:
        sock = put(
            unitd, f'unix:{unitd.listener}', f'unix:{new}', no_recv=True
        )

        # Nothing shows when the request of the router waits for main.
        time.sleep(1)

        with NoFreeDescriptor(router):
            os.kill(main, signal.SIGCONT)

            sock.settimeout(5)
            answer = sock.recv(4096)
            sock.close()

    finally:
        os.kill(main, signal.SIGCONT)

    assert b' 500 ' in answer, 'refused'
    assert 'truncated on message type 0 ' in unitd.read_log(), 'a reply'

    unitd.wait_for(lambda: not new.exists(), 'the socket file is removed')

    check_after(unitd)


def test_port_truncated_conf_store(unitd):
    """The descriptor of the configuration to store, from the controller."""

    start(unitd)

    with NoFreeDescriptor(unitd.process.pid):
        # The same listener: main opens no socket, it only stores.
        resp = put(unitd, f'unix:{unitd.listener}', read_timeout=5)

    assert resp['status'] == 500, 'not stored'
    assert 'Failed to store the configuration' in resp['body']
    assert 'control data truncated on message' in unitd.read_log()

    check_after(unitd)


def put_app(unitd, processes, **kwargs):
    if 'python' not in option.available['modules']:
        pytest.skip('requires the Python module')

    path = f'{option.test_dir}/python/empty'

    conf = {
        "listeners": {f'unix:{unitd.listener}': {"pass": "applications/app"}},
        "applications": {
            "app": {
                "type": "python",
                "path": path,
                "working_directory": path,
                "module": "wsgi",
                "processes": processes,
            }
        },
    }

    return client.put(
        url='/config',
        sock_type='unix',
        addr=unitd.control,
        body=json.dumps(conf),
        **kwargs,
    )


def children(pid):
    out = subprocess.run(
        ['ps', '-o', 'pid=', '--ppid', str(pid)],
        capture_output=True,
        text=True,
        check=False,
    )

    # ps exits with 1 both for no match and for an error, which it explains.
    assert out.returncode == 0 or not out.stderr, out.stderr

    return out.stdout.split()


def app_processes(unitd):
    """The children of the prototypes.  Router and controller have none."""

    return [pid for p in children(unitd.process.pid) for pid in children(p)]


# The router takes a few descriptors before the port arrives, and how many
# depends on the build.  Some of these numbers leave none for the port.
SPARE = range(8)

REFUSED = 'the router could not take the port of process'


def test_port_truncated_new_port_conf(unitd):
    """The port of a process that a new configuration starts."""

    router = start(unitd)

    for spare in SPARE:
        with NoFreeDescriptor(router, spare):
            resp = put_app(unitd, {"spare": 1, "max": 1}, read_timeout=5)

        assert resp.get('status') in (200, 500), f'{spare} spare: answered'

        check_after(unitd)

    assert REFUSED in unitd.read_log()


def test_port_truncated_new_port_request(unitd):
    """The port of a process that a request starts."""

    router = start(unitd)

    for spare in SPARE:
        assert 'success' in put_app(unitd, {"spare": 0, "max": 1})['body']

        with NoFreeDescriptor(router, spare):
            for _ in range(4):
                # The router closes a connection that it cannot serve.
                with contextlib.suppress(OSError):
                    http.get(
                        sock_type='unix', addr=unitd.listener, read_timeout=1
                    )

                assert len(app_processes(unitd)) <= 1, f'{spare} spare: max'

        assert unitd.get()['status'] == 200, f'{spare} spare: after'

        check_after(unitd)

    assert REFUSED in unitd.read_log()


APP = """
import os
import time


def application(environ, start_response):
    time.sleep(float(environ.get('HTTP_X_DELAY', '0')))
    body = str(os.getpid()).encode()
    start_response('200', [('Content-Length', str(len(body)))])
    return [body]
"""

ASGI_APP = """
import os


async def application(scope, receive, send):
    assert scope['type'] == 'http'

    await send({'type': 'http.response.start', 'status': 200})
    await send(
        {'type': 'http.response.body', 'body': str(os.getpid()).encode()}
    )
"""


def put_worker(unitd, module='wsgi', **conf):
    if 'python' not in option.available['modules']:
        pytest.skip('requires the Python module')

    path = Path(f'{unitd.dir}/app')
    path.mkdir()
    path.chmod(0o755)
    (path / 'wsgi.py').write_text(APP, encoding='utf-8')
    (path / 'asgi.py').write_text(ASGI_APP, encoding='utf-8')

    conf = {
        "listeners": {f'unix:{unitd.listener}': {"pass": "applications/app"}},
        "applications": {
            "app": {
                "type": "python",
                "path": str(path),
                "module": module,
                **conf,
            }
        },
    }

    body = client.put(
        url='/config',
        sock_type='unix',
        addr=unitd.control,
        body=json.dumps(conf),
    )['body']

    assert 'success' in body, unitd.read_log()


def get_app(unitd, read_timeout=5, **headers):
    return http.get(
        sock_type='unix',
        addr=unitd.listener,
        headers={'Host': 'x', 'Connection': 'close', **headers},
        read_timeout=read_timeout,
    )


def test_port_truncated_whoami(unitd):
    """The port of a new worker, from the worker to main.  The worker gets no
    answer and has to exit by itself."""

    start(unitd)
    put_worker(unitd, processes={"spare": 0, "max": 1, "idle_timeout": 1})

    # The prototype stays, and the worker exits after its idle timeout.
    assert get_app(unitd)['status'] == 200
    unitd.wait_for(lambda: not app_processes(unitd), 'no worker')

    with NoFreeDescriptor(unitd.process.pid):
        with contextlib.suppress(OSError):
            get_app(unitd, read_timeout=1)

    assert 'truncated on message type' in unitd.read_log(), 'the port'

    # The start ends with an error, and the next request starts a worker.
    assert get_app(unitd, read_timeout=15).get('status') in (200, 503)
    assert get_app(unitd)['status'] == 200


def test_port_truncated_thread_port(unitd):
    """The port of a thread of a worker, from the worker to the router."""

    router = start(unitd)
    put_worker(
        unitd,
        processes={"spare": 0, "max": 1, "idle_timeout": 60},
        threads=3,
    )

    lost = 'truncated on message type 13 stream #0'

    # How many descriptors the router takes before the port arrives depends on
    # the build and on the number of its threads.
    for spare in range(32):
        with NoFreeDescriptor(router, spare):
            with contextlib.suppress(OSError):
                get_app(unitd, read_timeout=2)

            # A thread can send its port after the request is answered.
            time.sleep(0.5)

        if lost in unitd.read_log():
            break

        assert 'success' in client.get(
            url='/control/applications/app/restart',
            sock_type='unix',
            addr=unitd.control,
        )['body']

    assert lost in unitd.read_log()

    unitd.wait_for(
        lambda: 'is asked to exit' in unitd.read_log(), 'the worker is replaced'
    )
    time.sleep(0.5)

    begin = time.monotonic()
    socks = [
        http.get(
            sock_type='unix',
            addr=unitd.listener,
            headers={'Host': 'x', 'X-Delay': '1', 'Connection': 'close'},
            no_recv=True,
        )
        for _ in range(3)
    ]

    for sock in socks:
        assert b' 200 ' in http.recvall(sock, read_timeout=5)[:20]
        sock.close()

    assert time.monotonic() - begin < 2.5, 'three threads'


@pytest.mark.parametrize('module', ['wsgi', 'asgi'])
def test_port_truncated_worker(unitd, module):
    """The port or the shared memory of the router, from the router to a
    worker.  The worker asks for them once, so it has to be replaced."""

    start(unitd)
    put_worker(unitd, module=module, processes=1)

    unitd.wait_for(lambda: app_processes(unitd), 'a worker')

    worker = app_processes(unitd)[0]

    # The worker exits meanwhile, so its limits cannot be restored.
    with contextlib.suppress(ProcessLookupError):
        with NoFreeDescriptor(int(worker)):
            assert get_app(unitd, read_timeout=5).get('status') != 200

    assert 'control data truncated' in unitd.read_log()

    unitd.wait_for(
        lambda: worker not in app_processes(unitd), 'the worker is replaced'
    )

    for _ in range(4):
        assert get_app(unitd)['status'] == 200


# It sleeps before it starts the response: until then the worker has sent no
# segment of shared memory to the router.
BUSY_APP = """
import os
import sys
import threading
import time

def application(environ, start_response):
    if 'HTTP_X_MAIN' in environ:
        # Only the main thread of a worker keeps such a request.
        if threading.current_thread() is not threading.main_thread():
            os._exit(0)
        print('long request in', os.getpid(), file=sys.stderr, flush=True)
        # Until the test creates the file, for a minute at most.
        for _ in range(600):
            if os.path.exists(environ['HTTP_X_MAIN']):
                break
            time.sleep(0.1)
    size = int(environ.get('CONTENT_LENGTH') or 0)
    body = environ['wsgi.input'].read(size)
    start_response('200', [('Content-Length', str(len(body)))])
    return [body]
"""

# One thread: the long request holds the main thread of the worker.
BUSY_ASGI_APP = """
import asyncio
import os
import sys

async def application(scope, receive, send):
    headers = dict(scope['headers'])
    if b'x-main' in headers:
        print('long request in', os.getpid(), file=sys.stderr, flush=True)
        # Until the test creates the file, for a minute at most.
        for _ in range(600):
            if os.path.exists(headers[b'x-main']):
                break
            await asyncio.sleep(0.1)
    body = b''
    more = True
    while more:
        message = await receive()
        body += message.get('body', b'')
        more = message.get('more_body', False)
    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [(b'content-length', str(len(body)).encode())],
        }
    )
    await send({'type': 'http.response.body', 'body': body})
"""


@pytest.mark.parametrize('module', ['wsgi', 'asgi'])
def test_port_truncated_busy_worker(unitd, module, request):
    """The lost worker still runs a long request.  Its slot is given back, so
    with "processes": 1 the replacement starts beside it."""

    if 'python' not in option.available['modules']:
        pytest.skip('requires the Python module')

    router = start(unitd)
    path = Path(f'{unitd.dir}/app')
    path.mkdir()
    path.chmod(0o755)
    (path / 'wsgi.py').write_text(BUSY_APP, encoding='utf-8')
    (path / 'asgi.py').write_text(BUSY_ASGI_APP, encoding='utf-8')

    body = client.put(
        url='/config',
        sock_type='unix',
        addr=unitd.control,
        body=json.dumps(
            {
                "listeners": {
                    f'unix:{unitd.listener}': {"pass": "applications/app"}
                },
                "applications": {
                    "app": {
                        "type": "python",
                        "path": str(path),
                        "module": module,
                        "processes": 1,
                        "threads": 2 if module == 'wsgi' else 1,
                    }
                },
            }
        ),
    )['body']
    assert 'success' in body, unitd.read_log()

    # The long request has to run on the main thread: a main thread that is
    # idle reads the QUIT and passes it on to the others by itself.  A wsgi
    # worker that gives it to the other thread exits, and the next one tries.
    def taken():
        log = unitd.read_log()
        return (
            re.search(r'long request in (\d+)', log)
            or select.select([busy], [], [], 0)[0]
        )

    release = Path(f'{unitd.dir}/release')
    # A failed test must not leave the long request waiting.
    request.addfinalizer(release.touch)

    for _ in range(50):
        busy = http.get(
            sock_type='unix',
            addr=unitd.listener,
            headers={
                'Host': 'x',
                'X-Main': str(release),
                'Connection': 'close',
            },
            no_recv=True,
        )

        unitd.wait_for(taken, 'the long request is taken')
        found = re.search(r'long request in (\d+)', unitd.read_log())

        if found:
            break

        busy.close()

    else:
        pytest.fail(f'no main thread\n{unitd.read_log()}')

    worker = found[1]

    def takes_requests():
        """What the old worker loses when it stops taking requests."""
        proc = f'/proc/{worker}'

        try:
            if module == 'wsgi':
                # The idle thread exits.
                return len(os.listdir(f'{proc}/task'))

            # The event loop stops watching the port of the application.
            watched = 0

            for info in Path(f'{proc}/fdinfo').iterdir():
                with contextlib.suppress(FileNotFoundError):
                    watched += info.read_text().count('tfd:')

            return watched

        except (FileNotFoundError, ProcessLookupError):
            pytest.fail(f'the old worker is gone\n{unitd.read_log()}')

    # The answer to this request takes the first segment of the worker.
    echo = socket.socket(socket.AF_UNIX)
    echo.connect(unitd.listener)
    echo.sendall(
        b'POST / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n'
        b'Content-Length: 8000\r\n\r\n'
    )
    time.sleep(1)

    before = takes_requests()

    with NoFreeDescriptor(router):
        echo.sendall(b'x' * 8000)
        unitd.wait_for(
            lambda: 'is asked to exit' in unitd.read_log(), 'the worker is told'
        )

    # The worker reads the QUIT some time after that notice.  Until it does,
    # it can take a request, and the router cannot read the answer, as it has
    # not got the segment.
    unitd.wait_for(
        lambda: takes_requests() < before, 'the old worker stops taking requests'
    )

    # The replacement starts beside the shortage and can lose a descriptor too.
    # wait_for() counts polls, not time, so keep a deadline of its own here,
    # well inside the minute of the long request.
    deadline = time.monotonic() + 10

    while get_app(unitd, read_timeout=10).get('status') != 200:
        assert time.monotonic() < deadline, 'the replacement answers'
        time.sleep(0.1)

    # The old worker takes no more requests, so the replacement serves these
    # while the long request still runs.
    for _ in range(8):
        assert get_app(unitd, read_timeout=10)['status'] == 200

    assert worker in app_processes(unitd), 'the long request still runs'
    assert not select.select([busy], [], [], 0)[0], 'it is not answered yet'
    release.touch()

    # It is answered, not cut.  The answer fails when it needs the segment that
    # the router has not got.
    assert http.recvall(busy, read_timeout=15).startswith(b'HTTP/1.1 ')

    unitd.wait_for(
        lambda: worker not in app_processes(unitd), 'the old worker exits'
    )

    echo.close()
    busy.close()
