import os
import signal
import socket
import time
from pathlib import Path

import pytest

from conftest import pid_by_name
from unit import port as port_map
from unit.control import Control

client = Control()


def listeners(*addrs):
    return {
        "listeners": {addr: {"pass": "routes"} for addr in addrs},
        "routes": [{"action": {"return": 200}}],
        "applications": {},
    }


def wait_status(**kwargs):
    for _ in range(50):
        try:
            return client.get(**kwargs)['status']
        except (pytest.fail.Exception, OSError, KeyError):
            time.sleep(0.1)

    pytest.fail('no response from the listener')


def test_unix_socket_file_failed_apply(skip_alert, temp_dir):
    skip_alert(r'bind\(.*failed', r'failed to apply new conf')

    addr = f'{temp_dir}/listener.sock'

    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as busy:
        busy.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        busy.bind(('127.0.0.1', port_map.port(8081)))
        busy.listen()

        assert 'error' in client.conf(
            listeners(f'unix:{addr}', '127.0.0.1:8081')
        ), 'the other listener is in use'

    # The answer can come before main removes the file.
    for _ in range(50):
        if not Path(addr).exists():
            break

        time.sleep(0.1)

    assert not Path(addr).exists(), 'socket file removed'

    assert 'success' in client.conf(listeners(f'unix:{addr}')), 'retry'
    assert client.get(sock_type='unix', addr=addr)['status'] == 200


def test_unix_socket_file_router_restart(skip_alert, skip_fds_check, temp_dir):
    skip_fds_check(router=True)

    addr = f'{temp_dir}/listener.sock'

    assert 'success' in client.conf(listeners(f'unix:{addr}', '127.0.0.1:8080'))
    assert client.get(sock_type='unix', addr=addr)['status'] == 200

    pid = pid_by_name('unit: router')
    skip_alert(fr'process {pid} exited on signal 9')
    os.kill(int(pid), signal.SIGKILL)

    assert wait_status(sock_type='unix', addr=addr) == 200, 'unix'
    assert wait_status() == 200, 'tcp'
