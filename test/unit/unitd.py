"""A unitd of a test's own.

conftest's shared unitd takes no extra command line options and must not
exit.  A test of an option, of a start that fails or of an exit starts
another one, in a directory of its own: with the "unitd" fixture, or with
the class when it has to prepare files before the start.

A socket address here is what socket.connect() takes: the path of a UNIX
socket, "\\0name" for an abstract one, or (host, port).
"""

import ctypes
import grp
import json
import os
import pwd
import re
import shutil
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

from unit.http import HTTP1
from unit.log import Log
from unit.option import option
from unit.utils import public_dir

# Well above the time of a start or an exit, well below a wait for ever.
TIMEOUT = 30

GET = b'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n'


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def has_ipv6():
    try:
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as sock:
            sock.bind(('::1', 0))
            return True
    except OSError:
        return False


def nobody():
    try:
        return pwd.getpwnam('nobody')
    except KeyError:
        pytest.skip('requires the "nobody" user')


def nogroup():
    for name in ('nogroup', 'nobody'):
        try:
            return grp.getgrnam(name)
        except KeyError:
            pass

    pytest.skip('requires the "nogroup" or "nobody" group')


def raw(addr, data=GET, peer=None):
    """Send data to addr and return the response as it is.

    The response is b'' when unitd closed the connection with none, and
    b'connect: ...' when connect() failed.  With peer, which is (uid, gid,
    groups), a child process with these credentials sends the request.
    """
    if peer is not None:
        return _as_peer(peer, addr, data)

    if not isinstance(addr, tuple):
        family = socket.AF_UNIX
    else:
        family = socket.AF_INET6 if ':' in addr[0] else socket.AF_INET

    resp = b''

    with socket.socket(family, socket.SOCK_STREAM) as sock:
        # A unitd that does not answer must fail the test, not hang it.
        sock.settimeout(5)

        try:
            sock.connect(addr)
        except OSError as e:
            return f'connect: {e}'.encode()

        # A rejected peer is closed right after accept(), so the send can
        # fail with EPIPE or ECONNRESET.  That is the same result as a
        # close with no response.
        try:
            sock.sendall(data)

            while chunk := sock.recv(4096):
                resp += chunk

        except ConnectionError:
            pass

    return resp


def _as_peer(peer, addr, data):
    uid, gid, groups = peer

    r, w = os.pipe()
    pid = os.fork()

    if pid == 0:
        os.close(r)

        try:
            os.setgroups(groups)
            os.setgid(gid)
            os.setuid(uid)

            resp = raw(addr, data)

        except Exception as e:  # pylint: disable=broad-except
            resp = f'error: {e}'.encode()

        os.write(w, resp)
        os._exit(0)

    os.close(w)

    with os.fdopen(r, 'rb') as pipe:
        resp = pipe.read()

    os.waitpid(pid, 0)

    return resp


def req(method, url, addr, body=b''):
    """A request of the client of unit.http: the response is parsed."""
    if isinstance(addr, tuple):
        where = {'addr': addr[0], 'port': addr[1]}
    else:
        where = {'sock_type': 'unix', 'addr': addr}

    return getattr(HTTP1(), method)(url=url, body=body, **where)


def _text(addr):
    """addr as an option of unitd takes it."""
    if isinstance(addr, tuple):
        return f'{addr[0]}:{addr[1]}'

    return 'unix:' + ('@' + addr[1:] if addr[0] == '\0' else addr)


# What unitd logs at alert level when it stops, as in conftest.run().
EXIT_ALERTS = (
    r'read signalfd\(4\) failed',
    r'sendmsg.+failed',
    r'recvmsg.+failed',
)

# Known and not fixed: a unitd that is stopped before its controller has
# learnt that the router applied the configuration of the start says that it
# failed to apply it, and still exits with status 0.  With a control socket
# a test waits for Unitd.applied() first.  With "--control none" it cannot
# see that moment, and skips these in what a stop has logged.
STOPPED_EARLY = (
    r'failed to apply the configuration file',
    r'failed to apply previous configuration',
)

CLONE_NEWNS = 0x00020000
MS_RDONLY = 1
MS_REMOUNT = 32
MS_BIND = 4096
MS_REC = 16384
MS_PRIVATE = 1 << 18


def read_only(*read_only, writable=()):
    """A preexec_fn for a unitd that sees these directories as a container
    with a read-only root file system sees its root: no file can be created
    or written in them.  The writable directories, which may lie inside, are
    its volumes.

    The child gets a mount namespace of its own and changes the mounts of
    that namespace only: each directory becomes a mount of itself, and the
    read-only ones are then remounted with MS_BIND, which sets the flag of
    the mount and never the one of the file system.  "/" is always among
    them.  Needs root, as mount() does."""

    libc = ctypes.CDLL(None, use_errno=True)
    outside = os.readlink('/proc/self/ns/mnt')

    def mount(source, target, flags):
        if libc.mount(source, os.fsencode(target), None, flags, None) != 0:
            errno = ctypes.get_errno()
            raise OSError(errno, f'mount({target}): {os.strerror(errno)}')

    def namespace():
        if libc.unshare(CLONE_NEWNS) != 0:
            raise OSError(ctypes.get_errno(), 'unshare(CLONE_NEWNS)')

        # Never remount in the namespace of the caller.
        if os.readlink('/proc/self/ns/mnt') == outside:
            raise OSError('no new mount namespace')

        mount(b'none', '/', MS_REC | MS_PRIVATE)

        for path in (*read_only, *writable):
            mount(os.fsencode(path), path, MS_BIND)

        for path in ('/', *read_only):
            mount(b'none', path, MS_REMOUNT | MS_BIND | MS_RDONLY)

    return namespace


def can_read_only():
    """Whether read_only() works here: not without root, and not in a
    container that may not mount."""

    if os.geteuid() != 0:
        return False

    try:
        subprocess.run(['true'], preexec_fn=read_only(), check=True)

    except (OSError, subprocess.SubprocessError):
        return False

    return True


class Unitd:
    """A unitd in a directory of its own.  start() takes the address of the
    control socket and, when it has one, of the status socket; the default
    of control and status=True are socket files in that directory.  "none"
    is no control socket or no pid file.  In an option, "{dir}" is the
    directory.
    """

    def __init__(self):
        self.unitd = f'{option.current_dir}/build/sbin/unitd'

        if not Path(self.unitd).is_file():
            pytest.skip('could not find unitd')

        self.dir = tempfile.mkdtemp(prefix='unit-test-unitd-')
        Log.temp_dirs.append(self.dir)
        public_dir(self.dir)

        self.log = f'{self.dir}/unit.log'
        self.listener = f'{self.dir}/app.sock'
        self.control = f'{self.dir}/control.unit.sock'
        self.status = None
        self.sockets = []
        self.pid = f'{self.dir}/unit.pid'
        self.state = f'{self.dir}/state'
        self.stderr = f'{self.dir}/stderr.log'
        self.tmp = self.dir
        self.process = None

    def returning(self, status):
        """A configuration that answers every request with status."""
        return {
            "listeners": {f"unix:{self.listener}": {"pass": "routes"}},
            "routes": [{"action": {"return": status}}],
        }

    def start(self, *args, pid=None, control=None, status=None, **popen):
        """Starts unitd; pid and control default to files in self.dir.

        A second start in the same directory finds what the first unitd
        left there, and its stderr is added to that of the first."""

        self.sockets = []

        if control == 'none':
            sockets = ['--control', 'none']

        else:
            # A path can also be the text of the option.
            if isinstance(control, str):
                control = control.removeprefix('unix:')

            self.control = control or self.control
            self.sockets.append(self.control)
            sockets = ['--control', _text(self.control)]

        if status:
            self.status = (
                f'{self.dir}/status.unit.sock' if status is True else status
            )
            self.sockets.append(self.status)
            sockets += ['--status', _text(self.status)]

        env = os.environ.copy()

        # As in conftest.unit_run(): PYTHONHOME must not be set for pytest.
        pythonhome = env.pop('UNIT_PYTHONHOME', None)
        if pythonhome:
            env['PYTHONHOME'] = pythonhome

        builddir = f'{option.current_dir}/build'

        # As conftest.unit_run() does for the unitd of the suite.
        if option.user:
            args = ('--user', option.user, *args)

        # What unitd reports before it opens its log goes to stderr.
        with open(self.stderr, 'a', encoding='utf-8') as stderr:
            self.process = subprocess.Popen(
                [
                    self.unitd,
                    '--no-daemon',
                    '--modulesdir',
                    f'{builddir}/lib/unit/modules',
                    '--statedir',
                    self.state,
                    '--pid',
                    pid or self.pid,
                    '--log',
                    self.log,
                    *sockets,
                    '--tmpdir',
                    self.tmp,
                    *[arg.replace('{dir}', self.dir) for arg in args],
                ],
                stdout=subprocess.DEVNULL,
                stderr=stderr,
                start_new_session=True,
                env=env,
                **popen,
            )

    def wait(self, *addrs):
        """Wait until unitd answers on addrs, by default on its sockets:
        its processes have started then."""
        deadline = time.monotonic() + TIMEOUT

        for addr in addrs or self.sockets:
            while True:
                try:
                    if raw(addr).startswith(b'HTTP/1.1 '):
                        break

                except socket.timeout:
                    pass

                assert self.process.poll() is None, 'unitd exited'
                assert time.monotonic() < deadline, f'no answer on {addr!r}'

                time.sleep(0.1)

    def quit(self, sig=signal.SIGQUIT, group=True):
        """Sends sig to the processes of unitd, or to main alone as a
        container runtime does, and returns the exit status of main.  The
        directory stays, for a look or for the next start."""

        if self.process is None:
            return None

        if self.process.poll() is None:
            if group:
                os.killpg(self.process.pid, sig)
            else:
                self.process.send_signal(sig)

            try:
                self.process.wait(timeout=30)

            except subprocess.TimeoutExpired:
                os.killpg(self.process.pid, signal.SIGKILL)
                self.process.wait(timeout=30)

        # No process of this unitd may outlive the test, whatever main did.
        for pid in self.left():
            try:
                os.kill(pid, signal.SIGKILL)

            except ProcessLookupError:
                pass

        return self.process.returncode

    def left(self):
        """The processes of the group of main that are not zombies.  After
        the exit of main there must be none."""

        pids = []

        for entry in Path('/proc').glob('[0-9]*'):
            try:
                stat = (entry / 'stat').read_text(errors='ignore')

            except OSError:
                continue

            # After the last ")": the state, the parent and the group.
            fields = stat[stat.rfind(')') + 1 :].split()

            if int(fields[2]) == self.process.pid and fields[0] != 'Z':
                pids.append(int(entry.name))

        return pids

    def stop(self):
        self.quit()

        # "--save-log" keeps the log, as it does for the unitd of the suite.
        if not option.save_log:
            shutil.rmtree(self.dir, ignore_errors=True)

    def alerts(self, skip=()):
        """The alerts in the log and on stderr, but for those of an exit."""
        return [
            line
            for line in self.read_log().splitlines()
            if '[alert]' in line
            and not any(re.search(s, line) for s in (*EXIT_ALERTS, *skip))
        ]

    def applied(self):
        """Waits for the control API and returns the configuration.  The
        controller answers only after the router has applied, or refused,
        the configuration of the start."""

        def config():
            try:
                resp = self.get('/config', addr=self.control)

            except (OSError, pytest.fail.Exception):
                return None

            return resp if resp.get('status') == 200 else None

        resp = self.wait_for(config, 'no answer from the control socket')

        return json.loads(resp['body'])

    def read_log(self):
        """unit.log and the stderr written before it existed."""
        text = ''

        for path in (self.stderr, self.log):
            if Path(path).exists():
                text += Path(path).read_text(encoding='utf-8', errors='replace')

        return text

    def get(self, url='/', addr=None):
        return HTTP1().get(
            url=url, sock_type='unix', addr=addr or self.listener
        )

    def default_paths(self):
        """The built-in control socket and pid file paths, from "--help"."""
        text = subprocess.run(
            [self.unitd, '--help'], capture_output=True, text=True, check=True
        ).stdout

        paths = {}

        for name in ('--control', '--pid'):
            found = re.search(
                rf'^  {name} .*?default: "([^"]+)"', text, re.M | re.S
            )
            assert found, f'{name} default in --help'
            paths[name] = Path(found.group(1).removeprefix('unix:'))

        return paths

    def wait_for(self, predicate, what):
        """Polls predicate for up to 10 s and returns its first true value."""
        for _ in range(100):
            value = predicate()
            if value:
                return value
            time.sleep(0.1)

        pytest.fail(f'{what}\n{self.read_log()}')


@pytest.fixture
def unitd(request):
    """unitd(*options, wait=True, ...) starts a Unitd and waits for its
    answer.  All of them are ended and removed after the test."""
    started = []

    def start(*args, wait=True, **kwargs):
        unit = Unitd()
        started.append(unit)

        Path(unit.state).mkdir()
        unit.start(*args, **kwargs)

        if wait:
            unit.wait()

        return unit

    yield start

    rep = getattr(request.node, 'rep_call', None)

    for unit in started:
        # Keep the log of this unitd when the test failed.
        if rep is not None and rep.failed:
            print(f'--- {unit.log} ---\n{unit.read_log()}')

        unit.stop()
