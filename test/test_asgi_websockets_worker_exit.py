import os
import re
import signal
import socket
import subprocess
import threading
import time

import pytest
from conftest import pid_by_name
from packaging import version

from unit import port as port_map
from unit.applications.lang.python import ApplicationPython
from unit.applications.websockets import ApplicationWebsocket

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.5')}
}

client = ApplicationPython(load_module='asgi')
ws = ApplicationWebsocket()

# The name of this application is in the process title.
APP = 'ws_worker_exit'

CLIENTS = 4
ROUNDS = 5

HANDSHAKE = (
    b'GET / HTTP/1.1\r\n'
    b'Host: localhost\r\n'
    b'Upgrade: websocket\r\n'
    b'Connection: Upgrade\r\n'
    b'Sec-WebSocket-Version: 13\r\n'
    b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n'
)

# Binary frames of 100 bytes with a zero mask.
FRAMES = (b'\x82\xe4\0\0\0\0' + b'x' * 100) * 4

ALERTS = (
    r'app process \d+ exited on signal 9',
    r'sendmsg.+failed',
    r'last message send failed',
)


def _flood(stop, opened):
    addr = ('127.0.0.1', port_map.port(8080))

    while not stop.is_set():
        try:
            with socket.create_connection(addr, 5) as sock:
                sock.settimeout(1)
                sock.sendall(HANDSHAKE)

                if b' 101 ' not in sock.recv(4096):
                    continue

                opened.append(1)

                while not stop.is_set():
                    sock.sendall(FRAMES)

        except OSError:
            time.sleep(0.01)


def _wait_for_app(unit_pid):
    """
    Return the application process of this unitd.  Another run of this test
    on the same machine has a process of the same name.
    """
    marker = f'unit: "{APP}" application'

    for _ in range(100):
        output = subprocess.check_output(
            ['ps', 'ax', '-o', 'pid=,ppid=,args=']
        ).decode()

        procs = [line.split(None, 2) for line in output.splitlines()]
        prototypes = {p[0] for p in procs if p[1] == str(unit_pid)}

        for proc in procs:
            if proc[1] in prototypes and proc[2:] and (
                proc[2].startswith(marker)
            ):
                return int(proc[0])

        time.sleep(0.05)

    raise AssertionError('no application process')


def _kill(app):
    os.kill(app, signal.SIGKILL)


def _restart(app):
    path = f'/control/applications/{APP}/restart'

    assert 'success' in client.conf_get(path), 'restart'

    os.kill(app, signal.SIGKILL)


@pytest.mark.parametrize('threads', [1, 4])
@pytest.mark.parametrize('stop_app', [_kill, _restart])
def test_asgi_websockets_worker_exit(skip_alert, unit_pid, stop_app, threads):
    """
    The router keeps working when an application process exits while its
    connections are in use.  With more than one thread, a connection uses
    the port of a thread, not the main port of the process.
    """
    skip_alert(*ALERTS)

    client.load('websockets/discard', name=APP, processes=1, threads=threads)

    router = pid_by_name('unit: router')
    assert router is not None

    stop = threading.Event()
    opened = []

    threads = [
        threading.Thread(target=_flood, args=(stop, opened), daemon=True)
        for _ in range(CLIENTS)
    ]

    for thread in threads:
        thread.start()

    try:
        count = 0

        for i in range(ROUNDS):
            # Clients of the last worker have to reach the new one.
            for _ in range(200):
                if len(opened) > count:
                    break
                time.sleep(0.05)

            assert len(opened) > count, f'round {i}: no connection'

            time.sleep(0.1)

            app = _wait_for_app(unit_pid)
            count = len(opened)
            stop_app(app)

            time.sleep(0.2)

            assert pid_by_name('unit: router') == router, f'round {i}'

    finally:
        stop.set()

        for thread in threads:
            thread.join(10)


def _open():
    # The new process answers after the old one is gone.
    for _ in range(100):
        resp, sock, _ = ws.upgrade()

        if resp['status'] == 101:
            return sock

        sock.close()
        time.sleep(0.05)

    raise AssertionError('no connection')


@pytest.mark.skipif(
    not os.path.isdir('/proc/self/fd'), reason='needs /proc/<pid>/fd'
)
@pytest.mark.parametrize('threads', [1, 4])
def test_asgi_websockets_worker_exit_release(skip_alert, unit_pid, threads):
    """
    The router keeps the port of a process that exited only until the last
    connection releases it.  Then it closes the descriptor and unmaps the
    queue of the port.
    """
    skip_alert(*ALERTS)

    client.load('websockets/discard', name=APP, processes=1, threads=threads)

    router = pid_by_name('unit: router')
    assert router is not None

    def used():
        fds = len(os.listdir(f'/proc/{router}/fd'))

        with open(f'/proc/{router}/maps', encoding='utf-8') as maps:
            shm = len(re.findall(r'unit\.\d+\.[0-9a-f]+', maps.read()))

        return fds, shm

    def replace_app():
        sock = _open()
        ws.frame_write(sock, ws.OP_BINARY, b'x' * 100)

        os.kill(_wait_for_app(unit_pid), signal.SIGKILL)

        # The router closes the connections of the process.
        try:
            while sock.recv(4096):
                pass

        except OSError:
            pass

        sock.close()

    def used_with_connection():
        sock = _open()
        ws.frame_write(sock, ws.OP_BINARY, b'x' * 100)
        time.sleep(0.2)

        try:
            return used()

        finally:
            sock.close()

    for _ in range(2):
        replace_app()

    before = used_with_connection()

    for _ in range(ROUNDS):
        replace_app()

    after = used_with_connection()

    assert after[0] < before[0] + ROUNDS, 'descriptors'
    assert after[1] < before[1] + ROUNDS, 'mappings'
