"""Responses that wait for shared memory: a response larger than
"limits"/"shm", to a client that does not read, leaves the router with all
of it.
"""

import json
import re
import select
import signal
import socket
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest
from unit.applications.lang.wasm_component import ApplicationWasmComponent
from unit.option import option
from unit.unitd import Unitd
from unit.utils import waitforfiles

prerequisites = {
    'modules': {'wasm-wasi-component': 'any'},
    'features': {'cargo_component': True},
}

SIZE = 32 * 1024 * 1024


@pytest.fixture
def unitd():
    instance = Unitd()
    instance.config = f'{instance.dir}/config.json'

    yield instance

    instance.stop()


def start(unitd):
    ApplicationWasmComponent.prepare_env('large_response')

    component = (
        f'{option.temp_dir}/wasm_component/large_response/target/'
        'wasm32-wasip1/release/test_wasi_component.wasm'
    )
    conf = {
        "listeners": {f"unix:{unitd.listener}": {"pass": "applications/app"}},
        "applications": {
            "app": {
                "type": "wasm-wasi-component",
                "processes": 1,
                "limits": {"shm": 10 * 1024 * 1024},
                "component": component,
            }
        },
    }
    Path(unitd.config).write_text(json.dumps(conf), encoding='utf-8')

    unitd.start('--config', unitd.config)

    assert waitforfiles(unitd.listener, unitd.control), unitd.read_log()


def send(unitd, query):
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(30)
    sock.connect(unitd.listener)
    sock.sendall(
        f'GET /?{query} HTTP/1.1\r\nHost: localhost\r\n'
        'Connection: close\r\n\r\n'.encode()
    )
    return sock


def read_all(sock):
    with sock:
        data = b''.join(iter(lambda: sock.recv(1024 * 1024), b''))

    head, _, body = data.partition(b'\r\n\r\n')

    return head, body


def fill_shm(unitd):
    sock = send(unitd, SIZE)

    # The response has started; give it time to fill the shared memory.
    assert select.select([sock], [], [], 10)[0], 'response'
    time.sleep(1)

    return sock


def test_wasm_component_shm_wait(unitd):
    start(unitd)
    first = fill_shm(unitd)

    # One response waits for shared memory for its headers, one for its body.
    headers = send(unitd, '5&4000')
    body = send(unitd, SIZE)

    time.sleep(1)
    assert not select.select([headers], [], [], 0)[0], 'headers wait'

    # Read all at once: an unread response can hold all of the shared memory.
    with ThreadPoolExecutor() as pool:
        first, headers, body = pool.map(read_all, (first, headers, body))

    # Not compared in the asserts: a diff of 32 MiB takes too long.
    complete = [r[1] == b'x' * SIZE for r in (first, body)]
    assert complete[0], 'first'
    assert b'h' * 4000 in headers[0], 'long header'
    assert headers[1] == b'x' * 5, 'short body'
    assert complete[1], 'second'

    # libunit's blocking wait reads the port next to the main thread.
    assert 'waits for a shared memory ack' not in unitd.read_log()


def test_wasm_component_shm_headers_turn(unitd):
    start(unitd)
    first = fill_shm(unitd)
    faster = threading.Event()

    def read_slowly():
        size = 0

        for data in iter(lambda: first.recv(65536), b''):
            size += len(data)
            faster.wait(0.02)

        return size

    with first, ThreadPoolExecutor() as pool:
        slow = pool.submit(read_slowly)

        # Room for the headers is found while the other body is being sent.
        with send(unitd, '5&4000') as headers:
            ready = select.select([headers], [], [], 5)[0]
            unfinished = not slow.done()
            faster.set()
            head, body = read_all(headers)

        assert unfinished, 'the other response ended too soon'
        assert ready, 'headers wait'
        assert head.startswith(b'HTTP/1.1 200'), 'status'
        assert b'h' * 4000 in head, 'long header'
        assert body == b'x' * 5, 'short body'
        assert slow.result() > SIZE, 'first'


# A SOCK_DGRAM port, as on macOS, does not report that the router is gone.
header = Path(option.current_dir) / 'build/include/nxt_auto_config.h'
seqpacket = re.search(
    r'^#define NXT_HAVE_AF_UNIX_SOCK_SEQPACKET\s+1$',
    header.read_text(),
    re.M,
)


@pytest.mark.skipif(not seqpacket, reason='needs AF_UNIX SOCK_SEQPACKET')
@pytest.mark.parametrize('sig', [signal.SIGTERM, signal.SIGQUIT])
def test_wasm_component_shm_quit(unitd, sig):
    start(unitd)

    with fill_shm(unitd):
        unitd.process.send_signal(sig)
        assert unitd.process.wait(timeout=30) == 0, 'exit status'
        assert not unitd.left(), 'processes left'
