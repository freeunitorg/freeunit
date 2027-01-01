import os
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

prerequisites = {
    'modules': {'python': lambda v: version.parse(v) >= version.parse('3.5')}
}

client = ApplicationPython(load_module='asgi')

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


@pytest.mark.parametrize('stop_app', [_kill, _restart])
def test_asgi_websockets_worker_exit(skip_alert, unit_pid, stop_app):
    """
    The router keeps working when an application process exits while its
    connections are in use.
    """
    skip_alert(
        r'app process \d+ exited on signal 9',
        r'sendmsg.+failed',
        r'last message send failed',
    )

    client.load('websockets/discard', name=APP, processes=1)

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
