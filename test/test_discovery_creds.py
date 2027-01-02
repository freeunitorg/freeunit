"""Main starts the controller and the router only when discovery reports the
modules.  When discovery ends before that, main must exit rather than stay up
with a control socket that no process accepts on.

A unitd that runs as root without CAP_SETGID cannot start discovery:
discovery switches to the unprivileged user, and setgid() fails.  This is
what a Kubernetes pod with runAsUser: 0 and "capabilities: {drop: [ALL]}"
does.

Each test starts its own unitd and reads its log.  No TCP port is used.
"""
import os
import shutil
import signal
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

from unit.option import option
from unit.utils import public_dir


@pytest.fixture
def work():
    path = tempfile.mkdtemp(prefix='unit-test-discovery-creds-')
    public_dir(path)

    yield path

    shutil.rmtree(path, ignore_errors=True)


def start(work, prefix=(), modules=None):
    unitd = f'{option.current_dir}/build/sbin/unitd'
    if not Path(unitd).is_file():
        pytest.skip('could not find unitd')

    Path(f'{work}/state').mkdir()

    return subprocess.Popen(
        [
            *prefix,
            unitd,
            '--no-daemon',
            '--modulesdir',
            modules or f'{option.current_dir}/build/lib/unit/modules',
            '--statedir',
            f'{work}/state',
            '--pid',
            f'{work}/unit.pid',
            '--log',
            f'{work}/unit.log',
            '--control',
            f'unix:{work}/control.unit.sock',
            '--tmpdir',
            work,
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )


def kill(process):
    try:
        os.killpg(process.pid, signal.SIGKILL)

    except ProcessLookupError:
        pass

    process.wait()


def wait_for(check):
    for _ in range(100):
        result = check()

        if result:
            return result

        time.sleep(0.1)

    return None


def check_exit(process, work):
    try:
        code = process.wait(timeout=10)

    except subprocess.TimeoutExpired:
        code = None

    finally:
        kill(process)

    log = Path(f'{work}/unit.log')
    text = ''
    if log.exists():
        text = log.read_text(encoding='utf-8', errors='replace')

    assert code is not None, f'unitd exits:\n{text}'
    assert code != 0, f'unitd exits with an error:\n{text}'
    assert 'discovery process' in text and 'exiting' in text, (
        f'discovery alert:\n{text}'
    )
    assert not Path(f'{work}/unit.pid').exists(), 'pid file is removed'
    assert not Path(f'{work}/control.unit.sock').exists(), (
        'control socket is removed'
    )

    return text


def state(pid):
    text = Path(f'/proc/{pid}/stat').read_text(encoding='utf-8')

    return text.rpartition(')')[2].split()[0]


@pytest.mark.parametrize('caps', ['-all,+setuid', '-all'])
def test_discovery_creds_root_without_setgid(require, work, caps):
    require({'privileged_user': True})

    if shutil.which('setpriv') is None:
        pytest.skip('requires setpriv(1)')

    process = start(
        work, ['setpriv', '--inh-caps=-all', f'--bounding-set={caps}', '--']
    )

    text = check_exit(process, work)

    assert 'setgid(' in text, f'setgid alert:\n{text}'


# SIGTERM ends discovery with exit code 0, SIGKILL with a signal status.
@pytest.mark.parametrize('signo', [signal.SIGTERM, signal.SIGKILL])
def test_discovery_ends_before_report(work, signo):
    # The only module is a FIFO, so discovery waits until a writer opens and
    # closes it.
    modules = Path(f'{work}/modules')
    modules.mkdir()
    modules.chmod(0o755)

    fifo = modules / 'fifo.unit.so'
    os.mkfifo(fifo)
    fifo.chmod(0o666)

    process = start(work, modules=str(modules))
    children = Path(f'/proc/{process.pid}/task/{process.pid}/children')

    def open_fifo():
        try:
            return os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)

        except OSError:
            return None

    try:
        if not children.exists():
            pytest.skip('requires the "children" file in /proc')

        fd = wait_for(open_fifo)
        assert fd is not None, 'discovery opens the module'

        pid = int(children.read_text(encoding='utf-8').split()[0])

        # On SIGTERM discovery finishes its work first, so it sends the report
        # and then exits.  Main must see the exit before the report.  So main
        # is stopped when it is idle, and it gets one more SIGCHLD before the
        # report comes: main handles its events in the order they come.
        assert wait_for(lambda: state(process.pid) == 'S'), 'main is idle'

        os.kill(process.pid, signal.SIGSTOP)
        assert wait_for(lambda: state(process.pid) == 'T'), 'main is stopped'

        os.kill(process.pid, signal.SIGCHLD)

        os.kill(pid, signo)
        os.close(fd)

        assert wait_for(lambda: state(pid) == 'Z'), 'discovery ends'

        os.kill(process.pid, signal.SIGCONT)

    except BaseException:
        kill(process)
        raise

    check_exit(process, work)
