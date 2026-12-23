"""An upstream that closes before the proxy has written the request.

The buffer of the request header holds a reference to the memory pool of the
request.  When the write fails, the proxy must release that buffer.  If it
does not, the pool of each such request stays in the router.

The upstream closes a connection right after the accept.  It polls accept(),
so most connections are closed before the router writes to them.  Then
write() fails with EPIPE.  A UNIX socket is used, because there the connect
does not wait for the event loop.

The test reads the resident memory (VmRSS) of the router, which runs one
thread.  An AddressSanitizer build holds freed memory, and with musl the
resident memory is not a stable measure, so there the test skips.
"""

import os
import platform
import socket
import sys
import time

import pytest

from conftest import pid_by_name
from conftest import run_process
from unit.applications.proto import ApplicationProto
from unit.option import option

client = ApplicationProto()

WARM_UP = 200
N = 20000

# A request pool that is not released is about 14 kB.  Only some of the closes
# come at the right moment, so the test needs many requests.  Without the leak
# the growth is 0.
LIMIT_KB = 512


def run_server(path):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.bind(path)
    os.chmod(path, 0o777)
    sock.listen(16)
    sock.setblocking(False)

    while True:
        try:
            conn, _ = sock.accept()
        except BlockingIOError:
            continue

        conn.close()


def wait_for_server(path):
    # A request that comes before the server listens fails with an alert.
    for _ in range(100):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            try:
                sock.connect(path)
                return

            except OSError:
                time.sleep(0.1)

    pytest.fail('upstream server did not start')


def rss_kb(pid):
    with open(f'/proc/{pid}/status', encoding='utf-8') as f:
        for line in f:
            if line.startswith('VmRSS:'):
                return int(line.split()[1])

    return None


def requests(count):
    headers = {'Host': 'localhost', 'Connection': 'close'}

    for i in range(6):
        headers[f'X-Pad-{i}'] = 'p' * 1000

    for _ in range(count):
        assert client.get(headers=headers)['status'] == 502, 'status'


@pytest.mark.skipif(sys.platform != 'linux', reason='reads /proc')
@pytest.mark.skipif(platform.libc_ver()[0] != 'glibc', reason='needs glibc')
def test_proxy_unsent_request_memory(temp_dir):
    if option.configure_flag['asan']:
        pytest.skip('AddressSanitizer holds freed memory')

    path = f'{temp_dir}/upstream.sock'

    run_process(run_server, path)
    wait_for_server(path)

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"proxy": f'http://unix:{path}'}}],
            "settings": {"listen_threads": 1},
        }
    ), 'proxy configuration'

    try:
        router = pid_by_name('unit: router')

        requests(WARM_UP)
        before = rss_kb(router)

        requests(N)
        growth = rss_kb(router) - before

        assert growth < LIMIT_KB, f'router memory grew by {growth} kB'

    finally:
        client.conf_delete('settings/listen_threads')
