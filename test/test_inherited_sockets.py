"""Listening sockets from the environment, and unitd started as a daemon.

Covers nxt_runtime_inherited_listen_sockets(), the NGINX variable,
nxt_runtime_systemd_listen_sockets(), the LISTEN_FDS and LISTEN_PID
variables, and nxt_process_daemon().

No listener of the configuration uses an inherited socket now, so no test
here expects that.
"""

import json
import os
import shutil
import signal
import socket
import subprocess
import time
from pathlib import Path

import pytest

from unit.option import option
from unit.unitd import Unitd

# The variables that the host may set; a test sets only its own.
INHERIT_VARS = ('NGINX', 'LISTEN_FDS', 'LISTEN_PID')

# The shell runs unitd in place of itself, so $$ is the pid of unitd.
SHELL_EXEC = 'exec 3<&"$1"; shift; {pid}exec "$@"'


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    stop_all(instance)


def stop_all(instance):
    """Stops the daemon named by the pid file, and the started process."""
    pid_file = Path(instance.pid)

    if pid_file.exists():
        text = pid_file.read_text(encoding='utf-8').strip()

        if text.isdigit():
            stop_pid(int(text))

    process = getattr(instance, 'process', None)

    if process is not None and process.poll() is None:
        stop_pid(process.pid)
        process.wait(timeout=30)

    shutil.rmtree(instance.dir, ignore_errors=True)


def stop_pid(pid):
    """Asks one pid to quit, then kills it, and waits until it is gone."""
    if not is_alive(pid):
        return

    os.kill(pid, signal.SIGQUIT)

    for _ in range(100):
        if not is_alive(pid):
            return

        time.sleep(0.1)

    os.kill(pid, signal.SIGKILL)


def is_alive(pid):
    """True while pid runs; a zombie has stopped and does not count."""
    try:
        with open(f'/proc/{pid}/stat', encoding='utf-8') as stat:
            state = stat.read().rsplit(')', 1)[1].split()[0]

    except (FileNotFoundError, ProcessLookupError):
        return False

    return state != 'Z'


def control_status(instance):
    """The status of GET /config on the control socket, or None."""
    if not Path(instance.control).exists():
        return None

    try:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(instance.control)

    except OSError:
        return None

    try:
        sock.sendall(
            b'GET /config HTTP/1.1\r\nHost: unit\r\n'
            b'Connection: close\r\n\r\n'
        )

        reply = b''

        while True:
            data = sock.recv(4096)

            if not data:
                break

            reply += data

    except OSError:
        return None

    finally:
        sock.close()

    line = reply.split(b'\r\n', 1)[0].split()

    if len(line) < 2 or not line[1].isdigit():
        return None

    return int(line[1])


def wait_for_control(instance):
    """Waits until unitd answers on its control socket."""
    instance.wait_for(
        lambda: control_status(instance) == 200,
        'unitd does not answer on its control socket',
    )


def listening_socket(instance):
    """A listening unix socket in the test directory."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.bind(f'{instance.dir}/inherited.sock')
    sock.listen(1)

    return sock


def launch(
    instance,
    env=None,
    daemon=False,
    fds=(),
    fd=None,
    shell_pid=False,
    stdin=None,
    stdout=None,
):
    """Starts unitd with its own environment and descriptors.

    daemon=False adds --no-daemon, as Unitd.start() does.  fd, when set, is
    a passed descriptor that the shell copies to 3, as systemd does;
    shell_pid makes the shell set LISTEN_PID to the pid of unitd.
    """
    unitd_env = os.environ.copy()

    for name in INHERIT_VARS:
        unitd_env.pop(name, None)

    # As in Unitd.start(): PYTHONHOME must not be set for pytest.
    pythonhome = unitd_env.pop('UNIT_PYTHONHOME', None)
    if pythonhome:
        unitd_env['PYTHONHOME'] = pythonhome

    unitd_env.update(env or {})

    builddir = f'{option.current_dir}/build'

    args = [
        instance.unitd,
        *([] if daemon else ['--no-daemon']),
        '--modulesdir',
        f'{builddir}/lib/unit/modules',
        '--statedir',
        instance.state,
        '--pid',
        instance.pid,
        '--log',
        instance.log,
        '--control',
        f'unix:{instance.control}',
        '--tmpdir',
        instance.dir,
    ]

    if fd is not None:
        script = SHELL_EXEC.format(pid='LISTEN_PID=$$ ' if shell_pid else '')
        args = ['sh', '-c', script, 'sh', str(fd), *args]

    with open(instance.stderr, 'w', encoding='utf-8') as stderr:
        return subprocess.Popen(
            args,
            stdin=stdin,
            stdout=stdout or subprocess.DEVNULL,
            stderr=stderr,
            start_new_session=True,
            env=unitd_env,
            pass_fds=fds,
        )


def write_state(instance, status):
    """A state configuration that answers every request with status."""
    Path(instance.state).mkdir()
    Path(f'{instance.state}/conf.json').write_text(
        json.dumps(instance.returning(status)), encoding='utf-8'
    )


def test_inherited_nginx_env_stays_foreground(unitd):
    sock = listening_socket(unitd)
    write_state(unitd, 204)

    # With an inherited socket unitd does not detach: it stays the process
    # that was started, and the pid file names that process.
    unitd.process = launch(
        unitd,
        env={'NGINX': f'{sock.fileno()};'},
        daemon=True,
        fds=(sock.fileno(),),
    )

    wait_for_control(unitd)

    assert unitd.process.poll() is None, 'unitd did not fork'
    assert Path(unitd.pid).read_text().strip() == str(
        unitd.process.pid
    ), 'pid file names the running process'

    sock.close()


def test_inherited_nginx_no_terminator_is_ignored(unitd):
    # A value without the ';' that ends a descriptor gives no socket, and
    # unitd still starts with its own listener.
    write_state(unitd, 204)

    unitd.process = launch(unitd, env={'NGINX': 'x'})

    wait_for_control(unitd)

    assert unitd.process.poll() is None, 'unitd is running'
    assert unitd.get()['status'] == 204, 'answers on its own listener'


def test_systemd_listen_for_own_pid_stays_foreground(unitd):
    sock = listening_socket(unitd)
    write_state(unitd, 204)

    # LISTEN_FDS=1 and LISTEN_PID of unitd itself: unitd keeps the
    # foreground mode that a service manager expects.
    unitd.process = launch(
        unitd,
        env={'LISTEN_FDS': '1'},
        daemon=True,
        fds=(sock.fileno(),),
        fd=sock.fileno(),
        shell_pid=True,
    )

    wait_for_control(unitd)

    assert unitd.process.poll() is None, 'unitd did not fork'
    assert Path(unitd.pid).read_text().strip() == str(
        unitd.process.pid
    ), 'pid file names the running process'

    sock.close()


@pytest.mark.parametrize(
    'env, shell_pid',
    [
        # LISTEN_PID names another process, so the variables are ignored.
        ({'LISTEN_FDS': '1', 'LISTEN_PID': str(os.getpid())}, False),
        # Malformed numbers are ignored.
        ({'LISTEN_FDS': 'x'}, True),
        ({'LISTEN_FDS': '-1'}, True),
        ({'LISTEN_FDS': ''}, True),
        ({'LISTEN_FDS': '1', 'LISTEN_PID': 'x'}, False),
        # One of the two variables is missing.
        ({'LISTEN_FDS': '1'}, False),
        ({}, True),
    ],
)
def test_systemd_listen_ignored_daemonizes(unitd, env, shell_pid):
    sock = listening_socket(unitd)
    write_state(unitd, 204)

    # Without a usable LISTEN_FDS and LISTEN_PID unitd is a daemon, as if
    # the variables were not set.
    unitd.process = launch(
        unitd,
        env=env,
        daemon=True,
        fd=sock.fileno(),
        fds=(sock.fileno(),),
        shell_pid=shell_pid,
    )

    assert unitd.process.wait(timeout=10) == 0, 'start command returns'

    wait_for_control(unitd)

    daemon = int(Path(unitd.pid).read_text().strip())

    assert daemon != unitd.process.pid, 'the daemon is a child'
    assert is_alive(daemon), 'the pid file names the running daemon'

    sock.close()


def test_daemon_detaches_and_serves(unitd):
    write_state(unitd, 204)

    stdin = open(f'{unitd.dir}/stdin', 'w+b')
    stdout = open(f'{unitd.dir}/stdout', 'wb')

    try:
        unitd.process = launch(unitd, daemon=True, stdin=stdin, stdout=stdout)

        # The start command returns while the server keeps running.
        assert unitd.process.wait(timeout=10) == 0, 'start command returns'

    finally:
        stdin.close()
        stdout.close()

    wait_for_control(unitd)

    assert unitd.get()['status'] == 204, 'answers on its own listener'

    pid = int(Path(unitd.pid).read_text().strip())

    assert pid != unitd.process.pid, 'pid file names the child'
    assert is_alive(pid), 'pid file names the running process'

    exe = os.readlink(f'/proc/{pid}/exe')
    assert os.path.realpath(exe) == os.path.realpath(unitd.unitd)

    assert os.getsid(pid) == pid, 'the daemon leads its own session'
    assert os.getsid(pid) != os.getsid(0), 'not the session of the test'

    assert os.readlink(f'/proc/{pid}/fd/0') == '/dev/null', 'stdin'
    assert os.readlink(f'/proc/{pid}/fd/1') == '/dev/null', 'stdout'


@pytest.mark.parametrize('sig', [signal.SIGTERM, signal.SIGQUIT])
def test_daemon_stops_on_signal(unitd, sig):
    write_state(unitd, 204)

    unitd.process = launch(unitd, daemon=True)

    assert unitd.process.wait(timeout=10) == 0, 'start command returns'

    wait_for_control(unitd)

    pid = int(Path(unitd.pid).read_text().strip())

    assert is_alive(pid), 'daemon runs'

    os.kill(pid, sig)

    unitd.wait_for(lambda: not is_alive(pid), 'daemon does not stop')

    assert not Path(unitd.pid).exists(), 'pid file is removed at exit'
