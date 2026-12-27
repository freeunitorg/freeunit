import fcntl
import grp
import json
import os
import platform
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


def requires_socket_file(path):
    """Skips the test when unitd cannot get the file of a Unix socket from
    the socket: this needs Linux 4.11 and CAP_NET_ADMIN."""

    with socket.socket(socket.AF_UNIX) as probe:
        probe.bind(str(path / 'probe'))

        try:
            os.close(fcntl.ioctl(probe, 0x89E0))  # SIOCUNIXFILE

        except OSError as err:
            pytest.skip(f'no file from a socket: {err}')


@pytest.fixture
def swap():
    """Gives a function that builds the library which replaces the socket
    file with another file: a symbolic link to a file, a hard link to
    a socket, or a socket that has no other name.  The function returns
    a descriptor of the other file, which can lose its name."""

    fds = []

    def _swap(path, sock, kind):
        lib = preload(path, 'bind_swap')
        other = path / 'other'
        link = f'{sock}.swap'

        if kind == 'file':
            other.write_text('other')
            os.symlink(other, link)

        else:
            if kind == 'bound':
                requires_socket_file(path)

            with socket.socket(socket.AF_UNIX) as bound:
                bound.bind(str(other))

            if kind == 'socket':
                os.link(other, link)

            else:
                other = other.rename(link)

        other.chmod(0o600)

        fds.append(os.open(other, os.O_PATH))

        return fds[-1], lib

    yield _swap

    for fd in fds:
        os.close(fd)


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
            nogroup = pwd.getpwnam('nobody').pw_gid
            args += ['--control-group', grp.getgrgid(nogroup).gr_name]
            gid = nogroup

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
@pytest.mark.parametrize('change', ['second_name', 'other_owner'])
def test_unix_mode_same_file(change, monkeypatch, tmp_path, unitd):
    """A socket file gets a second name right after bind(), or the file
    system shows a different owner for it, as bindfs can do.  It is still
    the file that bind() made, so its mode is set."""

    requires_socket_file(tmp_path)

    second_name = change == 'second_name'
    libc, version = platform.libc_ver()

    # Before glibc 2.33 fstat() is called under another name.
    if not second_name and libc == 'glibc':
        if tuple(map(int, version.split('.')[:2])) < (2, 33):
            pytest.skip('requires glibc 2.33')

    lib = preload(tmp_path, 'bind_swap' if second_name else 'fstat_owner')
    path = default_acl(Path(unitd.dir) / 'acl')

    unitd.control = str(path / 'control.unit.sock')
    unitd.listener = str(path / 'listener.sock')

    Path(unitd.state).mkdir()
    Path(f'{unitd.state}/conf.json').write_text(
        json.dumps(unitd.returning(200)), encoding='utf-8'
    )

    with monkeypatch.context() as context:
        context.setenv('LD_PRELOAD', lib)

        if second_name:
            context.setenv('BIND_SWAP_LINK', '1')

        unitd.start('--control-mode', '0660')

    unitd.wait_for(lambda: answers(unitd), 'no answer from the listener')

    for sock, access in ((unitd.control, 0o660), (unitd.listener, 0o666)):
        assert Path(sock).lstat().st_nlink == 1 + second_name, 'the names'
        assert mode(Path(sock)) == access, 'the mode'


def start_without_socket_file(unitd, monkeypatch, tmp_path, *args):
    """Starts unitd as a process without CAP_NET_ADMIN, with a listener in
    a directory with a default ACL."""

    lib = preload(tmp_path, 'no_siocunixfile')

    Path(unitd.state).mkdir()
    Path(f'{unitd.state}/conf.json').write_text(
        json.dumps(unitd.returning(200)), encoding='utf-8'
    )

    with monkeypatch.context() as context:
        context.setenv('LD_PRELOAD', lib)
        unitd.start(*args)


@requires_preload
def test_unix_mode_no_socket_file_no_change(monkeypatch, tmp_path, unitd):
    """bind() gives the mode, so nothing is left to change and there is
    nothing to report."""

    start_without_socket_file(unitd, monkeypatch, tmp_path)

    unitd.wait_for(lambda: answers(unitd), 'no answer from the listener')

    assert mode(Path(unitd.control)) == 0o600, 'the control socket'
    assert mode(Path(unitd.listener)) == 0o666, 'the listener socket'
    assert 'cannot check that' not in unitd.read_log()


@requires_preload
def test_listener_unix_mode_no_socket_file(monkeypatch, tmp_path, unitd):
    """A default ACL takes permissions away.  The mode is set by the path,
    with a warning."""

    sock = default_acl(Path(unitd.dir) / 'acl') / 'listener.sock'
    unitd.listener = str(sock)

    start_without_socket_file(unitd, monkeypatch, tmp_path)

    unitd.wait_for(lambda: answers(unitd), 'no answer from the listener')

    assert mode(sock) == 0o666, 'all users can connect'
    assert re.search(
        r'cannot check that "[^"]+/listener\.sock"',
        unitd.read_log(),
    )


@requires_preload
def test_control_unix_owner_no_socket_file(monkeypatch, tmp_path, unitd):
    """The same for the owner of the control socket."""

    if os.geteuid() != 0:
        pytest.skip('requires root')

    start_without_socket_file(
        unitd, monkeypatch, tmp_path, '--control-user', 'nobody'
    )

    unitd.wait_for(lambda: answers(unitd), 'no answer from the listener')

    owner = Path(unitd.control).lstat().st_uid

    assert owner == pwd.getpwnam('nobody').pw_uid, 'the owner of the option'
    assert re.search(
        r'cannot check that "[^"]+control[^"]+"', unitd.read_log()
    )


@requires_preload
@pytest.mark.parametrize('kind', ['file', 'socket', 'bound'])
def test_listener_unix_mode_other_file(
    kind, monkeypatch, requires_restart, skip_alert, swap, tmp_path
):
    """The socket file is replaced with another file right after bind().
    The mode of the other file does not change."""

    skip_alert(r'is not the socket that was created')

    sock = tmp_path / 'listener.sock'
    other, lib = swap(tmp_path, sock, kind)

    unit_stop()

    try:
        with monkeypatch.context() as context:
            context.setenv('LD_PRELOAD', lib)
            unit_run()

        client.conf(conf(sock))

        after = os.fstat(other)

        assert os.path.samestat(sock.stat(), after), 'the file was replaced'
        assert stat.S_IMODE(after.st_mode) == 0o600, 'the mode of the file'

    finally:
        unit_stop()


@requires_preload
@pytest.mark.parametrize('kind', ['file', 'socket', 'bound'])
def test_control_unix_mode_other_file(kind, monkeypatch, swap, unitd):
    """The same for the control socket: it is made under a temporary name,
    and it can get an owner too."""

    other, lib = swap(Path(unitd.dir), f'{unitd.control}.tmp', kind)
    before = os.fstat(other)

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

    after = os.fstat(other)

    assert stat.S_IMODE(after.st_mode) == 0o600, 'the mode of the other file'
    assert after.st_uid == before.st_uid, 'the owner of the other file'
    assert code not in (0, None), 'unitd did not start'
    assert 'is not the socket that was created' in unitd.read_log(), 'reason'
