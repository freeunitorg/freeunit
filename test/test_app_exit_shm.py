"""
Shared memory that the router sent to an application process which then died.

The process releases a chunk after it has read it.  A process that dies does
not, so the router has to.  Otherwise each death keeps the chunks busy until
the application is removed from the configuration.
"""

import errno
import mmap
import os
import re
import signal
import struct
import subprocess
import sys
import time
from pathlib import Path

import pytest
from conftest import pid_by_name
from packaging import version

from unit.applications.lang.python import ApplicationPython
from unit.applications.websockets import ApplicationWebsocket
from unit.option import option
from unit.utils import waitforfiles

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.5')}
}

APP = 'app_exit_shm'

# src/nxt_port_memory_int.h.  /proc/<pid>/maps shows whole pages, and a page
# can be 64K.
PAGE = mmap.PAGESIZE
SEGMENT_SIZE = (10 * 1024 * 1024 + 4096 + PAGE - 1) // PAGE * PAGE
FREE_MAP = 24
CHUNKS = 640


def _busy():
    """The busy chunks in the segments that the router allocates from."""

    # A retry reads the same router, so a router that died fails the test.
    router = int(pid_by_name('unit: router'))

    for _ in range(10):
        try:
            return _read_busy(router)

        except OSError as e:
            # A segment was unmapped after "maps" was read.
            if e.errno != errno.EIO:
                raise

    return _read_busy(router)


def _read_busy(router):
    busy = 0

    try:
        with open(f'/proc/{router}/maps', encoding='utf-8') as maps:
            segments = [
                start
                for start, end in (
                    (int(m[1], 16), int(m[2], 16))
                    for m in re.finditer(
                        # A build without memfd_create() uses shm_open().
                        r'^([0-9a-f]+)-([0-9a-f]+) '
                        r'.*(?:memfd:|/dev/shm/unit\.)',
                        maps.read(),
                        re.M,
                    )
                )
                if end - start == SEGMENT_SIZE
            ]

        with open(f'/proc/{router}/mem', 'rb', 0) as mem:
            for start in segments:
                mem.seek(start)
                header = mem.read(FREE_MAP + CHUNKS // 8)

                if struct.unpack_from('=i', header, 4)[0] == router:
                    free = int.from_bytes(header[FREE_MAP:], sys.byteorder)
                    busy += CHUNKS - bin(free).count('1')

    except PermissionError:
        pytest.skip('requires access to the memory of the router')

    return busy


def _wait_busy(check):
    for _ in range(100):
        busy = _busy()
        if check(busy):
            break
        time.sleep(0.05)

    return busy


def _pid(kind):
    # Only below this unitd: another run can have an application of this name.
    proto = pid_by_name(f'unit: "{APP}" prototype')
    assert proto is not None, 'no prototype'

    if kind == 'prototype':
        return int(proto)

    output = subprocess.check_output(['ps', 'ax', '-o', 'pid=,ppid=,args='])

    for line in output.decode().splitlines():
        pid, ppid, args = line.split(None, 2)

        if ppid == proto and args.startswith(f'unit: "{APP}" application'):
            return int(pid)

    raise AssertionError('no application process')


@pytest.fixture(autouse=True)
def _setup(skip_alert):
    if not sys.platform.startswith('linux') or sys.maxsize < 2**32:
        pytest.skip('requires 64-bit Linux')

    # A process killed before it answered anything counts for the restart
    # back-off, and the router logs an alert.
    skip_alert(
        r'process \d+ exited on signal 9',
        r'sendmsg.+failed',
        r'last message send failed',
        r'a process exited before it answered anything',
    )


def _requests(client, count):
    socks = []

    for i in range(1, count + 1):
        socks.append(
            client.get(
                headers={
                    'Host': 'localhost',
                    'X-Delay': '30',
                    'Connection': 'close',
                },
                no_recv=True,
            )
        )
        # The process has the request when it has acknowledged it.
        assert _wait_busy(lambda busy: busy >= i) == i, 'in flight'

    time.sleep(0.2)

    return socks


@pytest.mark.parametrize('count', [1, 10])
def test_app_exit_shm_requests(count):
    client = ApplicationPython(load_module='asgi')
    client.load('delayed', name=APP, processes=1)

    for _ in range(3):
        socks = _requests(client, count)

        os.kill(_pid('application'), signal.SIGKILL)

        for sock in socks:
            assert client.recvall(sock).startswith(b'HTTP/1.1 503')
            sock.close()

        assert _wait_busy(lambda busy: busy == 0) == 0, 'released'


def test_app_exit_shm_websocket():
    client = ApplicationPython(load_module='asgi')
    gate = f'{option.temp_dir}/stall-gate'

    # The test kills each process that it holds at the gate.
    client.load(
        'websockets/stall',
        name=APP,
        processes=1,
        environment={'UNIT_TEST_STALL_GATE': gate},
    )

    ws = ApplicationWebsocket()

    try:
        for _ in range(3):
            _, sock, _ = ws.upgrade()

            # The process does not read the frames after the first one.
            ws.frame_write(sock, ws.OP_TEXT, 'stall')

            for _ in range(10):
                ws.frame_write(sock, ws.OP_TEXT, 'x' * 20000)

            assert _wait_busy(lambda busy: busy >= 20) >= 20, 'frames are sent'

            os.kill(_pid('application'), signal.SIGKILL)

            assert _wait_busy(lambda busy: busy == 0) == 0, 'released'

            sock.close()

    finally:
        # Always release: a failed assert must not leave a process held.
        Path(gate + '.release').touch()


def test_app_exit_shm_live_process():
    """
    A prototype that dies takes the port of its live process with it.  The
    process still has its request, so the chunk is not the router's to
    release.
    """
    client = ApplicationPython()
    client.load('requeue_count', name=APP, processes=1)

    sock = client.get(
        headers={'Host': 'localhost', 'X-Delay': '2', 'Connection': 'close'},
        no_recv=True,
    )

    assert _wait_busy(lambda busy: busy == 1) == 1, 'in flight'
    time.sleep(0.2)

    os.kill(_pid('prototype'), signal.SIGKILL)

    assert client.recvall(sock).startswith(b'HTTP/1.1 503')
    sock.close()

    assert _busy() == 1, 'the process has it'

    assert _wait_busy(lambda busy: busy == 0) == 0, 'released by the process'


def _wait_exit(pid):
    """A zombie has exited too: its mapping and its lock are gone."""

    for _ in range(100):
        try:
            stat = Path(f'/proc/{pid}/stat').read_text(encoding='utf-8')
        except (FileNotFoundError, ProcessLookupError):
            return True

        if stat.rsplit(')', 1)[1].split()[0] == 'Z':
            return True

        time.sleep(0.05)

    return False


def _fork_and_die(client, base, headers):
    """A request whose process forks, leaves it to the child, and dies."""

    client.load('fork_request', name=APP, processes=1)

    sock = client.post(
        headers={
            'Host': 'localhost',
            'X-Fork': base,
            'Connection': 'close',
            **headers,
        },
        body='A' * 10000,
        no_recv=True,
    )

    assert client.recvall(sock).startswith(b'HTTP/1.1 503')
    sock.close()

    assert waitforfiles(f'{base}.child'), 'child lives'


@pytest.mark.parametrize('close_fds', ['', '1'])
def test_app_exit_shm_forked_child(temp_dir, close_fds):
    """
    The process forks and dies, and the child goes on with the request.  Its
    body must not become the body of another request, also when the child has
    closed all descriptors and has only the mapping.
    """
    client = ApplicationPython()
    base = f'{temp_dir}/fork'

    _fork_and_die(client, base, {'X-Close': close_fds})

    for _ in range(3):
        resp = client.post(body='B' * 10000)
        assert resp['body'] == 'B' * 10000, 'next request'

    assert _busy() == 1, 'the child has it'

    Path(f'{base}.go').touch()

    assert waitforfiles(f'{base}.done'), 'child has read the body'

    with open(f'{base}.done', encoding='utf-8') as done:
        assert done.read() == 'A' * 10000, 'body of the child'


def test_app_exit_shm_child_drops(temp_dir):
    """
    The child exits without the body.  Its chunk was skipped while the child
    lived, so the next death has to release it.
    """
    client = ApplicationPython()
    base = f'{temp_dir}/drop'

    _fork_and_die(client, base, {'X-Drop': '1'})

    assert client.post(body='B')['status'] == 200, 'new process'
    assert _busy() == 1, 'the child has it'

    child = int(Path(f'{base}.child').read_text(encoding='utf-8'))

    Path(f'{base}.go').touch()

    assert _wait_exit(child), 'child has exited'

    os.kill(_pid('application'), signal.SIGKILL)

    assert _wait_busy(lambda busy: busy == 0) == 0, 'released'
