import contextlib
import os
import pwd
import shutil
import signal
import socket
import stat
import struct
import subprocess
import time
from pathlib import Path

import pytest

from conftest import unit_run
from conftest import unit_stop
from unit.control import Control
from unit.option import option

client = Control()


def conf(addr):
    return {
        "listeners": {f'unix:{addr}': {"pass": "routes"}},
        "routes": [{"action": {"return": 200}}],
        "applications": {},
    }


def mode(path):
    return stat.S_IMODE(path.lstat().st_mode)


requires_swap = pytest.mark.skipif(
    option.system != 'Linux' or shutil.which('cc') is None,
    reason='requires Linux and a C compiler',
)


def swap_env(path, sock, kind):
    """Builds the library that replaces the socket file with another file:
    a hard link to a socket, a socket that is moved there, or a symbolic
    link to a file."""

    if option.configure_flag['asan']:
        pytest.skip('AddressSanitizer must be the first library')

    lib = path / 'bind_swap.so'
    other = path / 'other'
    link = f'{sock}.swap'

    subprocess.check_call(
        ['cc', '-shared', '-fPIC', '-o', str(lib)]
        + [f'{option.test_dir}/bind_swap.c', '-ldl']
    )

    if kind in ('socket', 'moved'):
        with socket.socket(socket.AF_UNIX) as bound:
            bound.bind(str(other))

        if kind == 'socket':
            os.link(other, link)

    else:
        other.write_text('other')
        os.symlink(other, link)

    other.chmod(0o600)

    if kind == 'moved':
        other.rename(link)

    return other, str(lib)


def test_listener_unix_mode(temp_dir):
    sock = Path(temp_dir) / 'listener.sock'

    assert 'success' in client.conf(conf(sock)), 'configure'

    assert stat.S_ISSOCK(sock.lstat().st_mode), 'socket'
    assert mode(sock) == 0o666, 'all users can connect'
    assert client.get(sock_type='unix', addr=str(sock))['status'] == 200


@pytest.mark.skipif(option.system != 'Linux', reason='requires Linux')
def test_listener_unix_mode_default_acl(temp_dir):
    """A default ACL of the directory that gives nothing to other users does
    not change who can connect."""

    path = Path(temp_dir) / 'acl'
    path.mkdir(mode=0o755)

    # u::rwx, g::---, o::---
    entries = ((0x01, 7), (0x04, 0), (0x20, 0))

    acl = struct.pack('<I', 2) + b''.join(
        struct.pack('<HHI', tag, perm, 0xFFFFFFFF) for tag, perm in entries
    )

    try:
        os.setxattr(path, 'system.posix_acl_default', acl)
    except OSError as err:
        pytest.skip(f'no default ACL: {err}')

    sock = path / 'listener.sock'

    assert 'success' in client.conf(conf(sock)), 'configure'
    assert mode(sock) == 0o666, 'all users can connect'
    assert client.get(sock_type='unix', addr=str(sock))['status'] == 200


@requires_swap
@pytest.mark.parametrize('kind', ['file', 'socket'])
def test_listener_unix_mode_other_file(
    kind, monkeypatch, requires_restart, skip_alert, tmp_path
):
    """The socket file is replaced with a link right after bind().  The mode
    of the file that the link names does not change."""

    skip_alert(r'bind\(.*failed', r'failed to apply new conf')

    sock = tmp_path / 'listener.sock'
    other, lib = swap_env(tmp_path, sock, kind)

    unit_stop()

    try:
        with monkeypatch.context() as context:
            context.setenv('LD_PRELOAD', lib)
            unit_run()

        res = client.conf(conf(sock))

        assert mode(other) == 0o600, 'the mode of the other file'

        if kind == 'file':
            assert 'error' in res, 'the file is not replaced'
            assert sock.samefile(other), 'the file was replaced'

        else:
            # The link is removed, and a new socket is made.
            assert 'success' in res, 'configure'
            assert not sock.samefile(other), 'a new socket'
            assert mode(sock) == 0o666, 'all users can connect'
            assert not list(tmp_path.glob('*.unit-bind')), 'no directory'

    finally:
        unit_stop()


def unitd_args(sock, path):
    return [
        f'{option.current_dir}/build/sbin/unitd',
        '--no-daemon',
        '--control',
        f'unix:{sock}',
        '--control-mode',
        '0666',
        '--control-user',
        'nobody',
        '--pid',
        'none' if path is None else str(path / 'unit.pid'),
        '--log',
        str(sock.parent / 'unit.log'),
        '--statedir',
        str(sock.parent),
        '--tmpdir',
        str(sock.parent),
        '--modulesdir',
        str(sock.parent),
    ]


@contextlib.contextmanager
def unitd(args, env=None):
    """Runs a second unitd and stops all its processes."""

    with subprocess.Popen(
        args, env=env, stderr=subprocess.DEVNULL, start_new_session=True
    ) as process:
        try:
            yield process

        finally:
            os.killpg(process.pid, signal.SIGTERM)

            try:
                process.wait(10)

            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)


def wait_owner(sock, uid):
    for _ in range(100):
        with contextlib.suppress(FileNotFoundError):
            if sock.lstat().st_uid == uid:
                return

        time.sleep(0.1)

    pytest.fail('no control socket')


requires_root = pytest.mark.skipif(
    os.geteuid() != 0, reason='requires root to give the socket away'
)


@requires_root
@requires_swap
@pytest.mark.parametrize('kind', ['file', 'socket', 'moved'])
def test_control_unix_mode_other_file(kind, tmp_path):
    """The control socket gets an owner.  A file that is put next to it
    while it is made keeps its mode and its owner."""

    sock = tmp_path / 'control.sock'
    other, lib = swap_env(tmp_path, f'{sock}.tmp', kind)
    # A moved socket has the new name already.
    path = Path(f'{sock}.tmp.swap') if kind == 'moved' else other
    ino = path.stat().st_ino
    uid = pwd.getpwnam('nobody').pw_uid

    env = os.environ | {'LD_PRELOAD': lib}

    with unitd(unitd_args(sock, tmp_path), env):
        wait_owner(sock, uid)

        assert mode(sock) == 0o666, 'the mode of the control socket'
        assert sock.stat().st_ino != ino, 'the new socket'

        if kind != 'moved':
            assert mode(other) == 0o600, 'the mode of the other file'
            assert other.stat().st_uid == 0, 'the owner of the other file'


@requires_root
def test_control_unix_owner_restart(tmp_path):
    """Without a pid file, and after a server that was killed while it made
    the socket, the next start uses the same names again."""

    sock = tmp_path / 'control.sock'
    left = tmp_path / 'control.sock.tmp.unit-bind'
    uid = pwd.getpwnam('nobody').pw_uid

    left.mkdir(mode=0o700)
    (left / 'control.sock.tmp').write_text('left')

    for _ in range(2):
        with unitd(unitd_args(sock, None)):
            wait_owner(sock, uid)

            assert mode(sock) == 0o666, 'the mode of the control socket'
            assert not left.exists(), 'no directory'

            with socket.socket(socket.AF_UNIX) as client_sock:
                client_sock.connect(str(sock))


@requires_root
def test_control_unix_owner_shared_directory(tmp_path):
    """A directory that others can write to is not used."""

    sock = tmp_path / 'control.sock'
    left = tmp_path / 'control.sock.tmp.unit-bind'

    left.mkdir()
    left.chmod(0o777)

    res = subprocess.run(
        unitd_args(sock, tmp_path),
        stderr=subprocess.PIPE,
        timeout=10,
        check=False,
    )

    assert res.returncode != 0, 'unitd did not start'
    assert b'is not a private directory' in res.stderr, 'the reason'
    assert not sock.exists(), 'no socket'
