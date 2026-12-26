import json
import os
import pwd
import re
import shutil
import socket
import stat
import struct
import subprocess
from pathlib import Path

import pytest

from conftest import unit_run
from conftest import unit_stop
from unit.control import Control
from unit.option import option
from unit.unitd import Unitd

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
    """Builds the library that replaces the socket file with a link to
    another file: a hard link to a socket, or a symbolic link to a file."""

    if option.configure_flag['asan']:
        pytest.skip('AddressSanitizer must be the first library')

    lib = path / 'bind_swap.so'
    other = path / 'other'
    link = f'{sock}.swap'

    subprocess.check_call(
        ['cc', '-shared', '-fPIC', '-o', str(lib)]
        + [f'{option.test_dir}/bind_swap.c', '-ldl']
    )

    if kind == 'socket':
        with socket.socket(socket.AF_UNIX) as bound:
            bound.bind(str(other))

        os.link(other, link)

    else:
        other.write_text('other')
        os.symlink(other, link)

    other.chmod(0o600)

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

    skip_alert(r'is not the socket that was created')

    sock = tmp_path / 'listener.sock'
    other, lib = swap_env(tmp_path, sock, kind)

    unit_stop()

    try:
        with monkeypatch.context() as context:
            context.setenv('LD_PRELOAD', lib)
            unit_run()

        client.conf(conf(sock))

        assert sock.samefile(other), 'the file was replaced'
        assert mode(other) == 0o600, 'the mode of the other file'

    finally:
        unit_stop()


@requires_swap
@pytest.mark.parametrize('kind', ['file', 'socket'])
def test_control_unix_mode_other_file(kind, tmp_path):
    """The same for the control socket: it is made under a temporary name,
    and it can get an owner too."""

    sock = tmp_path / 'control.sock'
    other, lib = swap_env(tmp_path, f'{sock}.tmp', kind)
    before = other.stat()

    args = [
        f'{option.current_dir}/build/sbin/unitd',
        '--no-daemon',
        '--control',
        f'unix:{sock}',
        '--control-mode',
        '0666',
        '--pid',
        str(tmp_path / 'unit.pid'),
        '--log',
        str(tmp_path / 'unit.log'),
        '--statedir',
        str(tmp_path),
        '--tmpdir',
        str(tmp_path),
        '--modulesdir',
        str(tmp_path),
    ]

    if os.geteuid() == 0:
        args += ['--control-user', 'nobody']

    # unitd does not start, because the file is not its socket any more.

    try:
        res = subprocess.run(
            args,
            env=os.environ | {'LD_PRELOAD': lib},
            stderr=subprocess.PIPE,
            timeout=10,
            check=False,
        )
        code, log = res.returncode, res.stderr

    except subprocess.TimeoutExpired:
        code, log = None, b''

    after = other.stat()

    assert stat.S_IMODE(after.st_mode) == 0o600, 'the mode of the other file'
    assert after.st_uid == before.st_uid, 'the owner of the other file'
    assert code not in (0, None), 'unitd did not start'
    assert b'is not the socket that was created' in log, 'the reason'


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def start_without_socket_file(unitd, monkeypatch, path, *args):
    """Starts unitd as a process without CAP_NET_ADMIN, with a listener."""

    if option.configure_flag['asan']:
        pytest.skip('AddressSanitizer must be the first library')

    lib = path / 'no_siocunixfile.so'

    subprocess.check_call(
        ['cc', '-shared', '-fPIC', '-o', str(lib)]
        + [f'{option.test_dir}/no_siocunixfile.c', '-ldl']
    )

    Path(unitd.state).mkdir()
    Path(f'{unitd.state}/conf.json').write_text(
        json.dumps(unitd.returning(200)), encoding='utf-8'
    )

    with monkeypatch.context() as context:
        context.setenv('LD_PRELOAD', str(lib))
        unitd.start(*args)


def answers(unitd):
    try:
        return unitd.get()['status'] == 200

    except (pytest.fail.Exception, OSError, KeyError):
        return False


@requires_swap
def test_unix_mode_no_warning(monkeypatch, tmp_path, unitd):
    """bind() gives the mode, so there is nothing to change or to report."""

    start_without_socket_file(unitd, monkeypatch, tmp_path)

    unitd.wait_for(lambda: answers(unitd), 'no answer from the listener')

    assert mode(Path(unitd.control)) == 0o600, 'the control socket'
    assert mode(Path(unitd.listener)) == 0o666, 'the listener socket'
    assert 'cannot check that' not in unitd.read_log()


@requires_swap
def test_control_unix_owner_warning(monkeypatch, tmp_path, unitd):
    """The owner is set as before, with a warning about 1.38."""

    if os.geteuid() != 0:
        pytest.skip('requires root')

    start_without_socket_file(
        unitd, monkeypatch, tmp_path, '--control-user', 'nobody'
    )

    unitd.wait_for(lambda: answers(unitd), 'no answer from the listener')

    owner = Path(unitd.control).lstat().st_uid

    assert owner == pwd.getpwnam('nobody').pw_uid, 'the owner of the option'
    assert re.search(
        r'deprecated: cannot check that "[^"]+control[^"]+"', unitd.read_log()
    )
