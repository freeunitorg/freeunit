import grp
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
from unit.utils import waitforfiles

client = Control()


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def conf(addr):
    return {
        "listeners": {f'unix:{addr}': {"pass": "routes"}},
        "routes": [{"action": {"return": 200}}],
        "applications": {},
    }


def mode(path):
    return stat.S_IMODE(path.lstat().st_mode)


def answers(unitd):
    try:
        return unitd.get()['status'] == 200

    except (pytest.fail.Exception, OSError, KeyError):
        return False


def default_acl(path):
    """Makes a directory with a default ACL that gives nothing to the group
    and to other users."""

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

    return path


requires_preload = pytest.mark.skipif(
    option.system != 'Linux' or shutil.which('cc') is None,
    reason='requires Linux and a C compiler',
)


def preload(path, name):
    """Builds a library from a file of the test directory, and returns the
    value of LD_PRELOAD.  The AddressSanitizer library of unitd must be the
    first.  There is none when the compiler put it into unitd."""

    lib = path / f'{name}.so'
    first = []

    subprocess.check_call(
        ['cc', '-shared', '-fPIC', '-o', str(lib)]
        + [f'{option.test_dir}/{name}.c', '-ldl']
    )

    if option.configure_flag['asan']:
        libs = subprocess.check_output(
            ['ldd', f'{option.current_dir}/build/sbin/unitd'], text=True
        )

        first = re.findall(r'=> (\S*/lib[^/\s]*asan[^/\s]*\.so\S*)', libs)

    return ' '.join(first + [str(lib)])


def swap_env(path, sock, kind):
    """Builds the library that replaces the socket file with a link to
    another file: a hard link to a socket, or a symbolic link to a file."""

    lib = preload(path, 'bind_swap')
    other = path / 'other'
    link = f'{sock}.swap'

    if kind == 'socket':
        with socket.socket(socket.AF_UNIX) as bound:
            bound.bind(str(other))

        os.link(other, link)

    else:
        other.write_text('other')
        os.symlink(other, link)

    other.chmod(0o600)

    return other, lib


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

    sock = default_acl(Path(temp_dir) / 'acl') / 'listener.sock'

    assert 'success' in client.conf(conf(sock)), 'configure'
    assert mode(sock) == 0o666, 'all users can connect'
    assert client.get(sock_type='unix', addr=str(sock))['status'] == 200


@pytest.mark.skipif(option.system != 'Linux', reason='requires Linux')
def test_control_unix_mode_default_acl(unitd):
    """The same for the control socket, which also gets its group."""

    sock = default_acl(Path(unitd.dir) / 'acl') / 'control.unit.sock'
    args = ['--control-mode', '0660']
    gid = os.getegid()

    if os.geteuid() == 0:
        try:
            gid = pwd.getpwnam('nobody').pw_gid
            args += ['--control-group', grp.getgrgid(gid).gr_name]

        except KeyError:
            pass

    unitd.control = str(sock)
    unitd.start(*args)

    assert waitforfiles(unitd.control), unitd.read_log()
    assert mode(sock) == 0o660, 'the mode of the option'
    assert sock.lstat().st_gid == gid, 'the group of the option'


@pytest.mark.skipif(option.system != 'Linux', reason='requires Linux')
def test_unix_mode_umask(unitd):
    """The modes of the socket files do not depend on the umask of unitd,
    and unitd has the same umask after it made the sockets."""

    Path(unitd.state).mkdir()
    Path(f'{unitd.state}/conf.json').write_text(
        json.dumps(unitd.returning(200)), encoding='utf-8'
    )

    mask = os.umask(0o027)

    try:
        unitd.start()

    finally:
        os.umask(mask)

    unitd.wait_for(lambda: answers(unitd), 'no answer from the listener')

    assert mode(Path(unitd.control)) == 0o600, 'the control socket'
    assert mode(Path(unitd.listener)) == 0o666, 'the listener socket'

    status = Path(f'/proc/{unitd.process.pid}/status').read_text()

    assert re.search(r'^Umask:\s+0027$', status, re.M), 'the umask of main'


@requires_preload
@pytest.mark.parametrize('proc', [True, False], ids=['proc', 'no_proc'])
def test_listener_unix_mode_no_fchmodat2(proc, monkeypatch, tmp_path, unitd):
    """Without fchmodat2() the mode is set through /proc.  Without /proc too,
    the socket keeps the mode that bind() gave it."""

    lib = preload(tmp_path, 'no_fchmodat')
    sock = default_acl(Path(unitd.dir) / 'acl') / 'listener.sock'

    unitd.listener = str(sock)

    Path(unitd.state).mkdir()
    Path(f'{unitd.state}/conf.json').write_text(
        json.dumps(unitd.returning(200)), encoding='utf-8'
    )

    with monkeypatch.context() as context:
        context.setenv('LD_PRELOAD', lib)

        if not proc:
            context.setenv('NO_PROC_CHMOD', '1')

        unitd.start()

    # The listener answers after main has set the mode.
    unitd.wait_for(lambda: answers(unitd), 'no answer from the listener')

    if proc:
        assert mode(sock) == 0o666, 'all users can connect'
        return

    assert mode(sock) == 0o600, 'the mode from bind()'

    assert re.search(
        r'fchmodat\("[^"]+/listener\.sock"\) failed \(22: [^)]+\), '
        r'chmod\("/proc/self/fd/\d+"\) failed \(2: ',
        unitd.read_log(),
    ), 'both calls and their errors'


@requires_preload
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


@requires_preload
@pytest.mark.parametrize('kind', ['file', 'socket'])
def test_control_unix_mode_other_file(kind, monkeypatch, unitd):
    """The same for the control socket: it is made under a temporary name,
    and it can get an owner too."""

    other, lib = swap_env(Path(unitd.dir), f'{unitd.control}.tmp', kind)
    before = other.stat()

    args = ['--control-mode', '0666']

    if os.geteuid() == 0:
        args += ['--control-user', 'nobody']

    with monkeypatch.context() as context:
        context.setenv('LD_PRELOAD', lib)
        unitd.start(*args)

    # unitd does not start, because the file is not its socket any more.

    try:
        code = unitd.process.wait(timeout=10)

    except subprocess.TimeoutExpired:
        code = None

    after = other.stat()

    assert stat.S_IMODE(after.st_mode) == 0o600, 'the mode of the other file'
    assert after.st_uid == before.st_uid, 'the owner of the other file'
    assert code not in (0, None), 'unitd did not start'
    assert 'is not the socket that was created' in unitd.read_log(), 'reason'
