"""The stderr of an application when the main log is a pipe (#1273).

A container runtime reads the log through a pipe.  If it is late, the pipe
gets full.  The router must go on then, so it writes with O_NONBLOCK.  But a
write of an application must wait, and not fail with EAGAIN.
"""

import array
import fcntl
import json
import os
import re
import signal
import sys
import termios
import threading
import time
from pathlib import Path

import pytest

from unit.option import option
from unit.unitd import Unitd

prerequisites = {'modules': {'python': 'any'}}

# Each request writes about 1000 bytes, so these fill a pipe of 64 KB.
REQUESTS = 100
PIPE_SIZE = 64 * 1024

# The Python name of it exists since 3.10.
F_SETPIPE_SZ = 1031


class Reader:
    """The reader of the log.  It reads until a test stops it: a debug build
    writes more than a pipe holds before the first request."""

    def __init__(self, path):
        self.fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
        self.text = ''
        self.start()

    def start(self):
        self.stopped = threading.Event()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        while not self.stopped.is_set():
            try:
                data = os.read(self.fd, 65536)
            except BlockingIOError:
                data = b''

            if data:
                self.text += data.decode(errors='replace')
            else:
                time.sleep(0.01)

    def stop(self):
        self.stopped.set()
        self.thread.join()

    def close(self):
        self.stop()
        os.close(self.fd)


@pytest.fixture
def unitd():
    instance = Unitd()
    os.mkfifo(instance.log, 0o666)
    os.chmod(instance.log, 0o666)
    instance.reader = Reader(instance.log)
    # A read of the pipe by its name would never end.
    instance.read_log = lambda: instance.reader.text

    Path(instance.state).mkdir()
    Path(f'{instance.state}/conf.json').write_text(
        json.dumps(
            {
                "listeners": {
                    f"unix:{instance.listener}": {"pass": "routes"}
                },
                "routes": [
                    {"match": {"uri": "/static"}, "action": {"return": 204}},
                    {"action": {"pass": "applications/app"}},
                ],
                "applications": {
                    "app": {
                        "type": "python",
                        "processes": 1,
                        "path": f"{option.test_dir}/python/stderr_print",
                        "working_directory": (
                            f"{option.test_dir}/python/stderr_print"
                        ),
                        "module": "wsgi",
                    }
                },
            }
        ),
        encoding='utf-8',
    )

    instance.start()
    instance.applied()

    yield instance

    instance.reader.close()
    instance.stop()


def fill(unitd):
    """Sends requests until the pipe is full, and one waits for it."""

    unitd.reader.stop()

    # The default size depends on the page size, and unitd can change it.
    if sys.platform.startswith('linux'):
        fcntl.fcntl(unitd.reader.fd, F_SETPIPE_SZ, PIPE_SIZE)

    answers = []

    def requests():
        for i in range(REQUESTS):
            try:
                status = unitd.get(url=f'/?line={i:03}')['status']

            except (OSError, KeyError, pytest.fail.Exception):
                # unitd has stopped.
                return

            answers.append(status)

    thread = threading.Thread(target=requests)
    thread.start()

    # Full: most of the pipe is used, and there is no answer for 1 second.
    count = -1
    idle = 0

    for _ in range(120):
        used = array.array('i', [0])
        fcntl.ioctl(unitd.reader.fd, termios.FIONREAD, used)

        full = used[0] > PIPE_SIZE // 2 and count == len(answers)
        idle = idle + 1 if full else 0
        count = len(answers)

        if idle == 4 or not thread.is_alive():
            break

        time.sleep(0.25)

    return thread, answers


def check_waits(unitd):
    thread, answers = fill(unitd)

    assert 0 < len(answers) < REQUESTS, 'a write waits for the reader'
    assert set(answers) == {200}, 'no write failed'

    assert unitd.get(url='/static')['status'] == 204, 'the router goes on'
    assert unitd.applied(), 'the control API answers'

    unitd.reader.start()
    thread.join(timeout=20)

    assert not thread.is_alive(), 'the write goes on'
    assert answers == [200] * REQUESTS, 'no request failed'

    unitd.wait_for(
        lambda: f'line={REQUESTS - 1:03}' in unitd.reader.text, 'last line'
    )

    lines = re.findall(r'line=(\d{3}) x{1000}$', unitd.reader.text, re.M)
    assert lines == [f'{i:03}' for i in range(REQUESTS)], 'no line is lost'


def test_python_stderr_pipe(unitd):
    check_waits(unitd)


def test_python_stderr_pipe_rotation(unitd):
    old = unitd.get()['body']

    # A new pipe under the name of the log, as logrotate would do it.

    os.rename(unitd.log, f'{unitd.log}.1')
    os.mkfifo(unitd.log, 0o666)
    os.chmod(unitd.log, 0o666)

    first = unitd.reader
    unitd.reader = Reader(unitd.log)

    os.kill(unitd.process.pid, signal.SIGUSR1)

    def rotated():
        unitd.get(url='/?rotated')
        return 'rotated xxx' in unitd.reader.text

    unitd.wait_for(rotated, 'rotation')
    first.close()

    assert unitd.get()['body'] == old, 'the same process'

    check_waits(unitd)

    # A process that the prototype starts now gets the new log too.

    unitd.reader.text = ''

    os.kill(int(old), signal.SIGKILL)

    def replaced():
        resp = unitd.get()
        return resp['status'] == 200 and resp['body'] != old

    unitd.wait_for(replaced, 'new process')

    check_waits(unitd)


@pytest.mark.parametrize('end', ['reads', 'closed'])
def test_python_stderr_pipe_stop(unitd, end):
    """A stop with a full pipe ends when the reader goes on or is gone."""

    thread, answers = fill(unitd)
    assert 0 < len(answers) < REQUESTS, 'a write waits for the reader'
    assert set(answers) == {200}, 'no write failed'
    assert thread.is_alive(), 'the last request waits, without an error'

    unitd.process.send_signal(signal.SIGTERM)

    if end == 'reads':
        unitd.reader.start()

    else:
        os.close(unitd.reader.fd)
        unitd.reader.fd = os.open('/dev/null', os.O_RDONLY)

    unitd.wait_for(lambda: unitd.process.poll() is not None, 'exit')
    assert unitd.process.returncode == 0, 'exit status'
    assert not unitd.left(), 'no process is left'

    thread.join(timeout=20)
