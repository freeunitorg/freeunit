"""A unitd of a test's own.

conftest's shared unitd takes no extra command line options and must not
exit.  A test of an option, of a start that fails or of an exit starts
another one, in a directory of its own: with the "unitd" fixture, or with
the class when it has to prepare files before the start.

A socket address here is what socket.connect() takes: the path of a UNIX
socket, "\\0name" for an abstract one, or (host, port).
"""

import grp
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
        public_dir(self.dir)

        self.log = f'{self.dir}/unit.log'
        self.listener = f'{self.dir}/app.sock'
        self.control = f'{self.dir}/control.unit.sock'
        self.status = None
        self.pid = f'{self.dir}/unit.pid'
        self.state = f'{self.dir}/state'
        self.stderr = f'{self.dir}/stderr.log'
        self.process = None
        self.sockets = []

    def returning(self, status):
        """A configuration that answers every request with status."""
        return {
            "listeners": {f"unix:{self.listener}": {"pass": "routes"}},
            "routes": [{"action": {"return": status}}],
        }

    def start(self, *args, pid=None, control=None, status=None, **popen):
        if control == 'none':
            sockets = ['--control', 'none']

        else:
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

        # What unitd reports before it opens its log goes to stderr.
        with open(self.stderr, 'w', encoding='utf-8') as stderr:
            self.process = subprocess.Popen(
                [
                    self.unitd,
                    '--no-daemon',
                    '--modulesdir',
                    f'{option.current_dir}/build/lib/unit/modules',
                    '--statedir',
                    self.state,
                    '--pid',
                    pid or self.pid,
                    '--log',
                    self.log,
                    '--tmpdir',
                    self.dir,
                    *sockets,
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

    def stop(self):
        """Ask unitd to quit and return its exit status."""
        self.process.send_signal(signal.SIGQUIT)

        return self.process.wait(timeout=TIMEOUT)

    def remove(self):
        """End unitd, with a kill if it does not quit, and remove its
        directory."""
        if self.process is not None and self.process.poll() is None:
            try:
                self.stop()
            except subprocess.TimeoutExpired:
                # unitd has child processes: kill the whole group.
                os.killpg(self.process.pid, signal.SIGKILL)
                self.process.wait(timeout=TIMEOUT)

        shutil.rmtree(self.dir, ignore_errors=True)

    def read_log(self):
        """unit.log and the stderr written before it existed."""
        text = ''

        for path in (self.stderr, self.log):
            if Path(path).exists():
                text += Path(path).read_text(encoding='utf-8', errors='replace')

        return text

    def alerts(self):
        return [s for s in self.read_log().splitlines() if '[alert]' in s]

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

        unit.remove()
