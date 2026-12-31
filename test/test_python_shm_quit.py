"""An application that waits for shared memory, and unitd stops or the
application restarts.

A response larger than "limits"/"shm", to a client that does not read, leaves
the application waiting for the router to free a segment.  When unitd stops,
the router exits and never frees it: the application must stop waiting, or
unitd does not exit.  A restart keeps the router, and the response must be
sent in full.
"""

import json
import re
import signal
import socket
import time
from pathlib import Path

import pytest
from unit.option import option
from unit.unitd import Unitd
from unit.utils import waitforfiles

prerequisites = {'modules': {'python': 'any'}}

SIZE = 32 * 1024 * 1024

# A SOCK_DGRAM port, as on macOS, does not report that the router is gone.
header = Path(option.current_dir) / 'build/include/nxt_auto_config.h'
pytestmark = pytest.mark.skipif(
    not re.search(
        r'^#define NXT_HAVE_AF_UNIX_SOCK_SEQPACKET\s+1$',
        header.read_text(),
        re.M,
    ),
    reason='needs AF_UNIX SOCK_SEQPACKET',
)


@pytest.fixture
def unitd():
    instance = Unitd()
    instance.config = f'{instance.dir}/config.json'

    yield instance

    instance.stop()


def waiting_request(unitd, threads=1):
    """Starts unitd, sends a request and does not read the response.  Returns
    the socket once the application waits for shared memory."""

    conf = {
        "listeners": {f"unix:{unitd.listener}": {"pass": "applications/app"}},
        "applications": {
            "app": {
                "type": "python",
                "processes": 1,
                "threads": threads,
                "limits": {"shm": 10 * 1024 * 1024},
                "path": f"{option.test_dir}/python/body_generate",
                "module": "wsgi",
            }
        },
    }
    Path(unitd.config).write_text(json.dumps(conf), encoding='utf-8')

    unitd.start('--config', unitd.config)

    assert waitforfiles(unitd.listener, unitd.control), unitd.read_log()

    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(30)
    sock.connect(unitd.listener)
    sock.sendall(
        b'GET / HTTP/1.1\r\nHost: localhost\r\n'
        + f'X-Length: {SIZE}\r\nConnection: close\r\n\r\n'.encode()
    )

    for _ in range(100):
        if 'waits for a shared memory ack' in unitd.read_log():
            return sock

        time.sleep(0.1)

    pytest.fail(f'the application does not wait\n{unitd.read_log()}')


@pytest.mark.parametrize('threads', [1, 3])
@pytest.mark.parametrize('sig', [signal.SIGTERM, signal.SIGQUIT])
def test_python_shm_quit(unitd, sig, threads):
    with waiting_request(unitd, threads):
        assert unitd.quit(sig, group=False) == 0, 'exit status'


def test_python_shm_restart(unitd):
    with waiting_request(unitd) as sock:
        resp = unitd.get(
            '/control/applications/app/restart', addr=unitd.control
        )
        assert 'success' in resp['body'], 'restart'

        # The restart reaches the application while it still waits.
        time.sleep(1)

        data = b''.join(iter(lambda: sock.recv(1024 * 1024), b''))

    assert data.partition(b'\r\n\r\n')[2].count(b'X') == SIZE, 'whole body'
