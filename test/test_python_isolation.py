import ctypes
import errno
import fcntl
import functools
import json
import os
import platform
import re
import shutil
import signal
import struct
import subprocess
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

from conftest import unit_instance
from conftest import unit_run
from conftest import unit_stop
from unit.applications.lang.python import ApplicationPython
from unit.option import option
from unit.status import Status

prerequisites = {'modules': {'python': 'any'}, 'features': {'isolation': True}}

client = ApplicationPython()


def get_cgroup(app_name):
    output = subprocess.check_output(
        ['ps', 'ax', '-o', 'pid', '-o', 'cmd']
    ).decode()

    pid = re.search(fr'(\d+)\s*unit: "{app_name}" application', output).group(1)

    cgroup = f'/proc/{pid}/cgroup'

    if not Path(cgroup).is_file():
        pytest.skip(f'no cgroup at {cgroup}')

    with open(cgroup, 'r', encoding='utf-8') as f:
        return f.read().rstrip()


def test_python_isolation_rootfs(is_su, require, temp_dir):
    isolation = {'rootfs': temp_dir}

    if not is_su:
        require(
            {
                'features': {
                    'isolation': [
                        'unprivileged_userns_clone',
                        'user',
                        'mnt',
                        'pid',
                    ]
                }
            }
        )

        isolation['namespaces'] = {
            'mount': True,
            'credential': True,
            'pid': True,
        }

    client.load('ns_inspect', isolation=isolation)

    assert not (
        client.getjson(url=f'/?path={temp_dir}')['body']['FileExists']
    ), 'temp_dir does not exists in rootfs'

    assert client.getjson(url='/?path=/proc/self')['body'][
        'FileExists'
    ], 'no /proc/self'

    assert not (
        client.getjson(url='/?path=/dev/pts')['body']['FileExists']
    ), 'no /dev/pts'

    assert not (
        client.getjson(url='/?path=/sys/kernel')['body']['FileExists']
    ), 'no /sys/kernel'

    ret = client.getjson(url='/?path=/app/python/ns_inspect')

    assert ret['body']['FileExists'], 'application exists in rootfs'


def host_mounts(path):
    # The mount points below path in the mount namespace of unitd, which is
    # also the one of the tests.  unitd makes the mounts of a rootfs in a
    # mount namespace of the prototype, so it never adds one here.
    points = [
        line.split(' ')[4]
        for line in Path('/proc/self/mountinfo').read_text().splitlines()
    ]

    return sorted(p for p in points if p.startswith(f'{path}/'))


def host_mount_id(point):
    # The kernel id of the mount on top at this mount point in the mount
    # namespace of unitd, or None.  Another mount at the same point has
    # another id.
    found = None

    for line in Path('/proc/self/mountinfo').read_text().splitlines():
        fields = line.split(' ')

        if fields[4] == str(point):
            found = int(fields[0])

    return found


def host_shared(path):
    # Whether the mount that path is on sends its mounts to other mount
    # namespaces: "shared" is the default of systemd, "private" the one of
    # the kernel.
    best = ('', False)

    for line in Path('/proc/self/mountinfo').read_text().splitlines():
        fields = line.split(' ')
        point = fields[4]
        optional = fields[6 : fields.index('-')]

        if (
            f'{path}/'.startswith(f'{point.rstrip("/")}/')
            and len(point) >= len(best[0])
        ):
            best = (point, any(f.startswith('shared:') for f in optional))

    return best[1]


def app_pids(name, kind='application'):
    # Another run of the tests on this host can have an application with the
    # same name.  All processes of a unitd are in its process group.
    output = subprocess.check_output(
        ['ps', 'ax', '-o', 'pgid', '-o', 'pid', '-o', 'cmd']
    ).decode()

    return [
        int(pid)
        for pgid, pid in re.findall(
            fr'^\s*(\d+)\s+(\d+)\s+unit: "{name}" {kind}', output, re.M
        )
        if int(pgid) == unit_instance['pgid']
    ]


def app_gone(name):
    return not app_pids(name, '(?:prototype|application)')


def app_mounts(pid):
    # The mounts in the mount namespace of the process, as (mount point,
    # id).  The kernel lists the mounts below the root of the process, with
    # paths relative to that root.
    try:
        lines = Path(f'/proc/{pid}/mountinfo').read_text().splitlines()

    except OSError:
        return []

    return sorted((line.split(' ')[4], int(line.split(' ')[0])) for line in lines)


def keeps_mounts(pid, mounts):
    # Whether the process still has all these mounts.  It can have more: a
    # mount of the host, for example of another run of the tests, reaches it
    # when the host mounts are shared.
    return set(mounts) <= set(app_mounts(pid))


def app_points(pid):
    return [point for point, _ in app_mounts(pid)]


def mount_ns(pid='self'):
    return os.readlink(f'/proc/{pid}/ns/mnt')


def language_deps_mounts(name):
    # The stdlib bind mount lands at <rootfs><stdlib dir>, and auto/modules/
    # python picks that directory as the sys.path entry whose basename is
    # "pythonX.Y".  It is /usr/lib/pythonX.Y only when unit was built against
    # the system interpreter; a toolcache, venv or /usr/local build mounts a
    # different prefix, so match the stdlib directory rather than assuming one.
    return [
        point
        for pid in app_pids(name)[:1]
        for point in app_points(pid)
        if re.search(r'/python\d+\.\d+', point)
    ]


def waitfor(predicate, timeout=50):
    for _ in range(timeout):
        if predicate():
            return True

        time.sleep(0.1)

    return False


def test_python_isolation_rootfs_no_language_deps(require, temp_dir):
    require({'privileged_user': True})

    isolation = {'rootfs': temp_dir, 'automount': {'language_deps': False}}
    client.load('empty', isolation=isolation)

    assert client.get()['status'] != 200, 'disabled language_deps'
    assert not language_deps_mounts('empty')

    isolation['automount']['language_deps'] = True

    client.load('empty', isolation=isolation)

    assert client.get()['status'] == 200, 'enabled language_deps'
    assert language_deps_mounts('empty'), 'language_deps mount'
    assert not host_mounts(temp_dir), 'no mount in the namespace of unitd'

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(lambda: app_gone('empty')), 'application exited'
    assert not host_mounts(temp_dir), 'no mount left'


# The first component of a language_deps destination: "usr" for a distro
# Python, "opt" for a toolcache Python (as in CI).
LANG_DEPS_TOP = ('usr', 'opt')


def lang_deps_paths(temp_dir):
    # Return the language_deps destinations, relative to the rootfs.  They
    # come from the module build.  To find them, load the application once
    # with a rootfs that has no symlink, and read its mount table.
    rootfs = Path(temp_dir) / 'plain'
    rootfs.mkdir()

    client.load('empty', isolation={'rootfs': str(rootfs)})

    assert client.get()['status'] == 200, 'plain rootfs'

    paths = [Path(point[1:]) for point in language_deps_mounts('empty')]
    assert paths, 'plain rootfs language_deps mount'

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(lambda: app_gone('empty')), 'plain rootfs exited'

    return paths


def lang_deps_tops(temp_dir):
    # Return the members of LANG_DEPS_TOP that start a language_deps
    # destination.
    tops = {path.parts[0] for path in lang_deps_paths(temp_dir)}

    return sorted(tops.intersection(LANG_DEPS_TOP))


def symlinked_rootfs(temp_dir):
    # Make each LANG_DEPS_TOP in the rootfs a symlink out of the rootfs.
    # mkdir -p follows the symlink and creates decoy/lib/... or
    # decoy/hostedtoolcache/...
    rootfs = Path(temp_dir) / 'r'
    decoy = Path(temp_dir) / 'decoy'

    rootfs.mkdir()
    decoy.mkdir()

    for top in LANG_DEPS_TOP:
        (rootfs / top).symlink_to('../decoy')

    return rootfs, decoy


def have_openat2(findall):
    # unitd uses openat2() when the build has it, unless the kernel refuses
    # the call.  Then unitd logs a warning and takes the fallback.
    config = Path(option.current_dir) / 'build/include/nxt_auto_config.h'

    return re.search(
        r'^#define NXT_HAVE_OPENAT2\b', config.read_text(), re.M
    ) and not findall(r'openat2\(\) is not supported by the running kernel')


def wait_for_refusal(rootfs, tops, findall, wait_for_record):
    # Wait for the record of the refused destination.  Return the pid of
    # the prototype and the destination.
    tops_re = '|'.join(re.escape(top) for top in tops)
    record = (
        fr'\[alert\] (\d+)#\d+ mount destination '
        fr'({re.escape(str(rootfs))}/(?:{tops_re})/\S+): '
        fr'component "(?:{tops_re})" (.*)$'
    )

    found = wait_for_record(record, wait=50)
    assert found is not None, 'refusal logged'

    # The walk logs one reason with openat2() and another without it.
    if have_openat2(findall):
        reason = 'escapes rootfs or is not a directory: '
    else:
        reason = 'is a symlink or not a directory'

    assert found.group(3).startswith(reason), 'refusal reason'

    return found.group(1), found.group(2)


def test_python_isolation_rootfs_symlinked_mount_dst(
    findall, require, skip_alert, temp_dir, wait_for_record
):
    require({'privileged_user': True})

    # A destination whose path goes through a symlink out of the rootfs
    # is refused, and no directory is created behind the symlink.
    tops = lang_deps_tops(temp_dir)
    if not tops:
        pytest.skip('no language_deps destination under /usr or /opt')

    rootfs, decoy = symlinked_rootfs(temp_dir)

    skip_alert(r'mount destination .*', r'failed to apply', r'process .* exited')

    client.load('empty', isolation={'rootfs': str(rootfs)})

    assert client.get()['status'] != 200, 'symlinked destination refused'

    wait_for_refusal(rootfs, tops, findall, wait_for_record)

    assert sorted(p.name for p in decoy.iterdir()) == [], 'decoy is empty'
    assert not host_mounts(temp_dir), 'no mount in the namespace of unitd'


def test_python_isolation_rootfs_symlinked_mount_dst_no_unmount(
    findall, require, skip_alert, temp_dir, wait_for_record
):
    require({'privileged_user': True})

    # When the prototype refuses a destination because of a symlink, nothing
    # unmounts that destination: the path goes through the symlink.  The
    # prototype exits, and the kernel removes its mount namespace.
    tops = lang_deps_tops(temp_dir)
    if not tops:
        pytest.skip('no language_deps destination under /usr or /opt')

    rootfs, _ = symlinked_rootfs(temp_dir)

    skip_alert(r'mount destination .*', r'failed to apply', r'process .* exited')

    client.load('empty', isolation={'rootfs': str(rootfs)})
    client.get()

    pid, dst = wait_for_refusal(rootfs, tops, findall, wait_for_record)
    dst = re.escape(dst)

    assert wait_for_record(fr'process {pid} exited'), 'prototype exited'

    # The main process logs the exit and then, in the same handler, runs
    # nxt_isolation_unmount_all() as root.  It must not unmount at all.
    time.sleep(0.5)

    assert not findall(r'umount2\('), 'the main process unmounts nothing'
    assert dst and not host_mounts(temp_dir), 'no mount left'


def wait_for_failed_prototype(rootfs, wait_for_record):
    # The prototype refuses <rootfs>/proc and exits.  The main process logs
    # the exit and runs its cleanup in the same handler.
    found = wait_for_record(
        fr'\[alert\] (\d+)#\d+ mount destination '
        fr'{re.escape(str(rootfs))}/proc: ',
        wait=50,
    )
    assert found is not None, 'procfs destination refused'
    assert wait_for_record(fr'process {found.group(1)} exited')

    time.sleep(0.5)


def test_python_isolation_rootfs_symlinked_mount_dst_in_rootfs(
    findall, require, skip_alert, temp_dir, wait_for_record
):
    require({'privileged_user': True})

    # A destination that is a symlink to another mount in the rootfs is
    # not unmounted.  The procfs destination is mounted first.  It leaves
    # the rootfs, so the prototype stops before it mounts the tmpfs
    # destination, and the other mount stays.
    rootfs = Path(temp_dir) / 'r'
    other = rootfs / 'other'
    decoy = Path(temp_dir) / 'decoy'

    rootfs.mkdir()
    other.mkdir()
    decoy.mkdir()

    (rootfs / 'proc').symlink_to('../decoy')
    (rootfs / 'tmp').symlink_to('other')

    subprocess.check_call(['mount', '--bind', str(other), str(other)])

    try:
        assert host_mounts(temp_dir) == [str(other)], 'other mount'

        skip_alert(
            r'mount destination .*', r'failed to apply', r'process .* exited'
        )

        client.load('empty', isolation={'rootfs': str(rootfs)})
        client.get()

        wait_for_failed_prototype(rootfs, wait_for_record)

        assert host_mounts(temp_dir) == [str(other)], 'other mount stays'
        assert not findall(r'umount2\('), 'the main process unmounts nothing'

    finally:
        subprocess.call(['umount', str(other)], stderr=subprocess.DEVNULL)


def linked_rootfs(temp_dir, kind, tops):
    # A rootfs where the destinations of one kind of mount are behind a
    # link that stays in the rootfs, as "lib -> usr/lib" in a merged-usr
    # tree.  The mount follows such a link.
    rootfs = Path(temp_dir) / 'r'
    rootfs.mkdir()

    if kind == 'language_deps':
        for top in tops:
            (rootfs / f'real_{top}').mkdir()
            (rootfs / top).symlink_to(f'real_{top}')

    elif kind == 'tmpfs':
        (rootfs / 'var/tmp').mkdir(parents=True)
        (rootfs / 'tmp').symlink_to('var/tmp')

    elif kind == 'procfs':
        (rootfs / 'var/proc').mkdir(parents=True)
        (rootfs / 'proc').symlink_to('var/proc')

    return rootfs


def conf_two(rootfs, names):
    # Applications that share one rootfs, each with its own listener.
    script = f'{option.test_dir}/python/requeue_count'
    conf = {"listeners": {}, "applications": {}}

    for listener, name in zip(('*:8080', '*:8081'), names):
        path = Path(rootfs) / 'app/python' / name

        if not path.exists():
            path.parent.mkdir(parents=True, exist_ok=True)
            subprocess.check_call(['cp', '-r', script, str(path)])

        conf['listeners'][listener] = {"pass": f"applications/{name}"}
        conf['applications'][name] = {
            "type": client.get_application_type(),
            "processes": {"max": 2, "spare": 0},
            "path": f'/app/python/{name}',
            "working_directory": f'/app/python/{name}',
            "module": "wsgi",
            "isolation": {"rootfs": str(rootfs)},
        }

    return conf


def request(delay='0', tag=None, port=8080):
    headers = {'Host': 'localhost', 'X-Delay': delay, 'Connection': 'close'}

    if tag is not None:
        headers['X-Tag'] = tag
        headers['X-Log'] = '/tmp/log'

    return client.get(headers=headers, port=port)['status']


def tmp_log(pid):
    # The file /tmp/log of the application, read through its root.
    try:
        return Path(f'/proc/{pid}/root/tmp/log').read_text()

    except OSError:
        return None


@pytest.mark.parametrize('namespace', [False, True])
def test_python_isolation_rootfs_mount_namespace(namespace, require, temp_dir):
    require({'privileged_user': True})

    # The mounts of a rootfs are in a mount namespace of the application,
    # also when the configuration asks for none.  Then the root is still a
    # chroot(), which is not a mount.
    isolation = {'rootfs': temp_dir}

    if namespace:
        require({'features': {'isolation': ['mnt']}})
        isolation['namespaces'] = {'mount': True}

    client.load('empty', isolation=isolation)

    assert client.get()['status'] == 200

    pid = app_pids('empty')[0]
    points = app_points(pid)

    assert mount_ns(pid) != mount_ns(), 'mount namespace'
    assert '/tmp' in points and '/proc' in points, 'tmpfs and procfs'
    assert language_deps_mounts('empty'), 'language_deps'
    assert ('/' in points) == namespace, 'chroot() or pivot_root()'
    assert len(points) == len(set(points)), 'one mount per destination'
    assert not host_mounts(temp_dir), 'no mount in the namespace of unitd'

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(lambda: app_gone('empty')), 'application exited'
    assert not host_mounts(temp_dir), 'no mount left'


def test_python_isolation_rootfs_root_user_warning(
    require, temp_dir, wait_for_record
):
    require({'privileged_user': True})

    # The namespace that unitd adds for the mounts does not make "root"
    # in a chroot() safe.
    client.load('empty', isolation={'rootfs': temp_dir}, user='root')

    assert client.get()['status'] == 200
    assert wait_for_record(
        r'setting user "root" with "rootfs" is unsafe without "mount" '
        r'namespace isolation'
    ), 'warning'


@pytest.mark.parametrize('kind', ['language_deps', 'tmpfs', 'procfs'])
def test_python_isolation_rootfs_in_tree_link(
    findall, kind, require, temp_dir
):
    require({'privileged_user': True})

    # A destination of each kind of mount behind a link that stays in the
    # rootfs: the application starts, and nothing is left when it stops.
    # No alert is logged.
    tops = lang_deps_tops(temp_dir)

    if not have_openat2(findall) or (kind == 'language_deps' and not tops):
        pytest.skip('no destination behind a link')

    rootfs = linked_rootfs(temp_dir, kind, tops)

    client.load('empty', isolation={'rootfs': str(rootfs)})

    assert client.get()['status'] == 200, 'link in the rootfs'

    points = app_points(app_pids('empty')[0])
    behind = {
        'language_deps': tuple(f'/real_{top}/' for top in tops),
        'tmpfs': ('/var/tmp',),
        'procfs': ('/var/proc',),
    }[kind]

    assert any(p.startswith(behind) for p in points), 'mount behind the link'
    assert not host_mounts(temp_dir), 'no mount in the namespace of unitd'

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(lambda: app_gone('empty')), 'application exited'
    assert not host_mounts(temp_dir), 'no mount left'


# The number of the unshare() system call.
UNSHARE = {'aarch64': 97, 'x86_64': 272}


def refuse_unshare():
    # Install a seccomp filter in this process: unshare() fails with EPERM
    # and mount() works, as with "RestrictNamespaces=yes" of systemd.
    program = b''.join(
        struct.pack('HBBI', *instruction)
        for instruction in (
            (0x20, 0, 0, 0),  # Load the number of the system call.
            (0x15, 0, 1, UNSHARE[platform.machine()]),
            (0x06, 0, 0, 0x00050000 | errno.EPERM),  # SECCOMP_RET_ERRNO
            (0x06, 0, 0, 0x7FFF0000),  # SECCOMP_RET_ALLOW
        )
    )
    buffer = ctypes.create_string_buffer(program)
    fprog = struct.pack('HP', len(program) // 8, ctypes.addressof(buffer))

    # PR_SET_SECCOMP, SECCOMP_MODE_FILTER
    if ctypes.CDLL(None, use_errno=True).prctl(22, 2, fprog) != 0:
        raise OSError(ctypes.get_errno(), 'prctl(PR_SET_SECCOMP)')


def test_python_isolation_rootfs_mount_ns_refused_stored(
    monkeypatch, require, requires_restart, skip_alert, wait_for_record
):
    """The host refuses unshare(CLONE_NEWNS) and allows mount().  An
    application with a "rootfs" started there before unitd made the mounts
    in a mount namespace.  It still starts from the stored configuration
    then, with the mounts on the host and a warning, and no mount is left.
    An application that asks for "mount" is refused.  A symlink that the
    application user made in the rootfs does not lead the unmount to a mount
    of the host."""

    require({'privileged_user': True})

    if platform.machine() not in UNSHARE:
        pytest.skip('unknown number of unshare()')

    skip_alert(
        r'unshare\(',
        r'mount destination .*',
        r'failed to apply',
        r'process .* exited',
    )

    workdir = Path(tempfile.mkdtemp(prefix='unit-test-refused-'))
    workdir.chmod(0o755)

    try:
        rootfs = workdir / 'r'
        rootfs.mkdir()

        client.load('empty', isolation={'rootfs': str(rootfs)})

        assert client.get()['status'] == 200, 'mount namespace'
        assert not host_mounts(workdir), 'mount namespace, no host mount'

        conf = client.conf_get()

        unit_stop()

        (workdir / 'state').mkdir()
        (workdir / 'state/conf.json').write_text(json.dumps(conf))

        with monkeypatch.context() as context:
            context.setattr(Status, '_check_zeros', lambda: None)
            context.setattr(
                subprocess,
                'Popen',
                functools.partial(subprocess.Popen, preexec_fn=refuse_unshare),
            )
            unit_run(state_dir=str(workdir / 'state'))

        assert client.get()['status'] == 200, 'stored configuration'
        assert wait_for_record(
            r'\[warn\].+the host refuses a mount namespace for "empty"'
        ), 'warning'

        assert mount_ns(app_pids('empty')[0]) == mount_ns(), 'no namespace'

        mounts = host_mounts(workdir)
        assert f'{rootfs}/tmp' in mounts, 'tmpfs'

        assert 'success' in client.conf_get(
            '/control/applications/empty/restart'
        ), 'restart'
        assert client.get()['status'] == 200, 'restarted'
        # The new prototype can mount at the same directories before unitd
        # has unmounted the mounts of the old one.
        assert waitfor(lambda: host_mounts(workdir) == mounts), (
            'the same mounts'
        )

        assert 'success' in client.conf(
            {"mount": True}, 'applications/empty/isolation/namespaces'
        )
        assert client.get()['status'] == 503, '"mount" is refused'
        assert waitfor(lambda: not host_mounts(workdir)), 'no mount left'

        assert 'success' in client.conf_delete(
            'applications/empty/isolation/namespaces'
        )
        assert client.get()['status'] == 200, 'without "mount"'

        # unitd locks the rootfs directory for the unmount.  A process of the
        # application can hold that lock, and unitd then does not wait long.
        rootfs_fd = os.open(rootfs, os.O_RDONLY)

        try:
            fcntl.flock(rootfs_fd, fcntl.LOCK_EX)

            client.conf({"listeners": {}, "applications": {}})

            assert waitfor(lambda: app_gone('empty')), 'application exited'
            assert waitfor(lambda: not host_mounts(workdir)), (
                'no mount left at the end'
            )
            assert wait_for_record(r'\[warn\].+flock\(rootfs '), 'lock'

        finally:
            os.close(rootfs_fd)

        # The start fails at "proc".  "tmp" leads to a mount of the host.
        rootfs = workdir / 's'
        (rootfs / 'other').mkdir(parents=True)
        (rootfs / 'tmp').symlink_to('other')
        (rootfs / 'proc').symlink_to('../out')

        subprocess.check_call(
            ['mount', '-t', 'tmpfs', 'none', str(rootfs / 'other')]
        )
        theirs = host_mount_id(rootfs / 'other')

        client.load('empty', isolation={'rootfs': str(rootfs)})

        assert client.get()['status'] == 503, 'proc out of the rootfs'

        client.conf({"listeners": {}, "applications": {}})

        assert waitfor(lambda: app_gone('empty')), 'second exited'

        time.sleep(0.5)

        assert host_mount_id(rootfs / 'other') == theirs, 'theirs stays'
        assert host_mounts(workdir) == [f'{rootfs}/other'], 'no other mount'

    finally:
        unit_stop()

        if host_mounts(workdir):
            subprocess.call(['umount', '-l', str(workdir / 's/other')])

        if not host_mounts(workdir):
            shutil.rmtree(workdir, ignore_errors=True)


@pytest.mark.parametrize('change', ['removed', 'foreign', 'renamed'])
def test_python_isolation_rootfs_way_changed(
    change, findall, require, temp_dir
):
    require({'privileged_user': True})

    # While the application runs, its user changes the way to a mount:
    # removes a link in the path, points the link at a mount of the
    # operator that has the same path below it, or, in a rootfs with no
    # link, renames the directories so that the path leads to that mount.
    # When the application stops, its mounts are gone, the mount of the
    # operator stays, and no alert is logged.
    paths = lang_deps_paths(temp_dir)
    tops = sorted({p.parts[0] for p in paths}.intersection(LANG_DEPS_TOP))
    link = change != 'renamed'

    if not tops or (link and not have_openat2(findall)):
        pytest.skip('no destination behind a link')

    rootfs = linked_rootfs(temp_dir, 'language_deps' if link else None, tops)
    path = min(
        (p for p in paths if p.parts[0] in tops), key=lambda p: len(p.parts)
    )
    top = path.parts[0]
    other = rootfs / 'other' / path.relative_to(top)
    other.mkdir(parents=True)

    subprocess.check_call(['mount', '--bind', f'/{path}', str(other)])

    try:
        client.load('empty', isolation={'rootfs': str(rootfs)})

        assert client.get()['status'] == 200
        assert host_mounts(temp_dir) == [str(other)], 'mount of the operator'

        theirs = host_mount_id(other)

        if change == 'removed':
            (rootfs / top).unlink()

        elif change == 'foreign':
            (rootfs / top).unlink()
            (rootfs / top).symlink_to('other')

        else:
            (rootfs / top).rename(rootfs / 'moved')
            (rootfs / 'other').rename(rootfs / top)
            other = rootfs / path

        client.conf({"listeners": {}, "applications": {}})

        assert waitfor(lambda: app_gone('empty')), 'application exited'

        time.sleep(0.5)

        assert host_mount_id(other) == theirs, 'mount of the operator stays'
        assert host_mounts(temp_dir) == [str(other)], 'and no other'
        assert not findall(r'umount2\('), 'the main process unmounts nothing'

    finally:
        subprocess.call(['umount', '-l', str(other)])


@pytest.mark.parametrize('link', [True, False])
def test_python_isolation_rootfs_restart_overlap(
    findall, link, require, temp_dir
):
    require({'privileged_user': True})

    # After a restart the old prototype waits for its last request, and a
    # new one runs.  Each has its own mounts.  When the old one exits, the
    # new one keeps its mounts and the files in its tmpfs.
    tops = lang_deps_tops(temp_dir)

    if link and (not tops or not have_openat2(findall)):
        pytest.skip('no destination behind a link')

    rootfs = linked_rootfs(temp_dir, 'language_deps' if link else None, tops)

    assert 'success' in client.conf(conf_two(rootfs, ['requeue_count']))
    assert request() == 200

    old = app_pids('requeue_count', 'prototype')
    assert len(old) == 1, 'prototype'

    points = app_points(old[0])
    assert points and len(points) == len(set(points)), 'mounts'

    for tag in ('one', 'two'):
        with ThreadPoolExecutor(1) as pool:
            late = pool.submit(request, '4')
            time.sleep(0.5)

            assert 'success' in client.conf_get(
                '/control/applications/requeue_count/restart'
            )
            assert request(tag=tag) == 200, 'new prototype'

            both = app_pids('requeue_count', 'prototype')
            new = [pid for pid in both if pid not in old]

            assert len(both) == 2 and len(new) == 1, 'overlap'
            assert mount_ns(new[0]) != mount_ns(old[0]), 'own namespace'

            mounts = app_mounts(new[0])

            assert [p for p, _ in mounts] == points, 'the same destinations'
            assert not host_mounts(temp_dir), 'no mount of unitd'

            assert late.result() == 200, 'old prototype'

        assert waitfor(
            lambda: app_pids('requeue_count', 'prototype') == new
        ), 'old prototype exited'

        time.sleep(0.5)

        assert keeps_mounts(new[0], mounts), 'the new prototype keeps its mounts'
        assert tmp_log(new[0]) == f'{tag}\n', 'and its tmpfs'
        assert request() == 200, 'after the old prototype'

        old = new

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(lambda: app_gone('requeue_count')), 'application exited'
    assert not host_mounts(temp_dir), 'no mount left'


def test_python_isolation_rootfs_two_applications(require, temp_dir):
    require({'privileged_user': True})

    # Two applications in one rootfs have each their own mounts.  When one
    # stops, the other keeps its mounts and the files in its tmpfs.
    rootfs = Path(temp_dir) / 'r'
    rootfs.mkdir()

    conf = conf_two(rootfs, ['one', 'two'])

    assert 'success' in client.conf(conf)
    assert request(tag='one') == 200
    assert request(tag='two', port=8081) == 200

    one = app_pids('one', 'prototype')[0]
    two = app_pids('two', 'prototype')[0]
    mounts = app_mounts(two)

    assert mount_ns(one) != mount_ns(two), 'own namespace'
    assert app_points(one) == [p for p, _ in mounts], 'the same destinations'
    assert tmp_log(one) == 'one\n' and tmp_log(two) == 'two\n', 'own tmpfs'
    assert not host_mounts(temp_dir), 'no mount in the namespace of unitd'

    del conf['listeners']['*:8080']
    del conf['applications']['one']

    assert 'success' in client.conf(conf)
    assert waitfor(lambda: app_gone('one')), 'first application exited'

    time.sleep(0.5)

    assert keeps_mounts(two, mounts), 'the second keeps its mounts'
    assert request(tag='more', port=8081) == 200
    assert tmp_log(two) == 'two\nmore\n', 'and its tmpfs'

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(lambda: app_gone('two')), 'second application exited'
    assert not host_mounts(temp_dir), 'no mount left'


def test_python_isolation_rootfs_prototype_killed(
    require, skip_alert, temp_dir
):
    require({'privileged_user': True})

    # The prototype is killed while a process of the application serves a
    # request.  That process keeps its mounts as long as it lives, and
    # nothing is left when it is gone.
    rootfs = Path(temp_dir) / 'r'
    rootfs.mkdir()

    skip_alert(r'process \d+ exited on signal 9', r'app process \d+ exited')

    assert 'success' in client.conf(conf_two(rootfs, ['requeue_count']))
    assert request(tag='one') == 200

    proto = app_pids('requeue_count', 'prototype')[0]
    worker = app_pids('requeue_count')[0]
    mounts = app_mounts(worker)

    assert mounts, 'mounts'

    with ThreadPoolExecutor(1) as pool:
        late = pool.submit(request, '2')
        time.sleep(0.5)

        os.kill(proto, signal.SIGKILL)

        assert waitfor(
            lambda: proto not in app_pids('requeue_count', 'prototype')
        ), 'prototype killed'

        time.sleep(0.5)

        if worker in app_pids('requeue_count'):
            assert (
                keeps_mounts(worker, mounts) or not app_mounts(worker)
            ), 'mounts of the process'
            assert tmp_log(worker) in ('one\n', None), 'and its tmpfs'

        assert not host_mounts(temp_dir), 'no mount in the namespace of unitd'

        late.result()

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(lambda: app_gone('requeue_count')), 'application exited'
    assert not host_mounts(temp_dir), 'no mount left'


@pytest.mark.parametrize('where', ['tmp', 'rootfs'])
def test_python_isolation_rootfs_operator_mount(
    findall, require, temp_dir, where
):
    require({'privileged_user': True})

    # While the application runs, the operator mounts over a destination,
    # or the path of the rootfs is changed to lead to a tree with mounts of
    # the operator at the destinations.  These mounts stay when the
    # application stops.
    rootfs = Path(temp_dir) / 'r'
    decoy = Path(temp_dir) / 'decoy'
    link = Path(temp_dir) / 'link'

    rootfs.mkdir()
    link.symlink_to('r')

    client.load('empty', isolation={'rootfs': str(link)})

    assert client.get()['status'] == 200

    if where == 'tmp':
        theirs = [rootfs / 'tmp']

    else:
        theirs = [decoy / 'proc', decoy / 'tmp']

    try:
        for path in theirs:
            path.mkdir(parents=True, exist_ok=True)
            subprocess.check_call(['mount', '-t', 'tmpfs', 'none', str(path)])

        ids = [host_mount_id(path) for path in theirs]

        if where == 'rootfs':
            link.unlink()
            link.symlink_to('decoy')

        client.conf({"listeners": {}, "applications": {}})

        assert waitfor(lambda: app_gone('empty')), 'application exited'

        time.sleep(0.5)

        assert [host_mount_id(path) for path in theirs] == ids, 'they stay'
        assert host_mounts(temp_dir) == [str(p) for p in theirs], 'no other'
        assert not findall(r'umount2\('), 'the main process unmounts nothing'

    finally:
        for path in theirs:
            subprocess.call(['umount', '-l', str(path)])

        link.unlink()


def test_python_isolation_rootfs_host_submount(require, temp_dir):
    require({'privileged_user': True})

    # A language_deps source directory of the host has a mount below it.
    # The application gets a copy.  When the application stops, the mount
    # of the host stays, also when the host mounts are shared.
    path = min(lang_deps_paths(temp_dir), key=lambda p: len(p.parts))
    subs = [
        Path('/') / path / name
        for name in ('turtledemo', 'idlelib', 'tkinter', 'curses', 'dbm')
    ]
    subs = [sub for sub in subs if sub.is_dir() and not sub.is_mount()]

    if not subs:
        pytest.skip('no unused directory in the language_deps source')

    sub = subs[0]
    rootfs = Path(temp_dir) / 'r'
    data = Path(temp_dir) / 'data'

    rootfs.mkdir()
    data.mkdir()

    def sub_mounted():
        return str(sub) in [
            line.split(' ')[4]
            for line in Path('/proc/self/mountinfo').read_text().splitlines()
        ]

    subprocess.check_call(['mount', '--bind', str(data), str(sub)])

    try:
        client.load('empty', isolation={'rootfs': str(rootfs)})

        assert client.get()['status'] == 200
        assert f'/{path}/{sub.name}' in app_points(
            app_pids('empty')[0]
        ), 'copy in the application'

        client.conf({"listeners": {}, "applications": {}})

        assert waitfor(lambda: app_gone('empty')), 'application exited'

        time.sleep(0.5)

        assert sub_mounted(), 'mount of the host stays'
        assert not host_mounts(temp_dir), 'no mount left'

    finally:
        subprocess.call(['umount', '-l', str(sub)])


def test_python_isolation_rootfs_host_mount_after_start(require, temp_dir):
    require({'privileged_user': True})

    # The host mounts a directory below the rootfs after the application
    # started.  The application sees it when the host mounts are shared, as
    # systemd makes them.  With private host mounts it does not: the
    # application must be restarted.
    rootfs = Path(temp_dir) / 'r'
    late = rootfs / 'late'
    data = Path(temp_dir) / 'data'

    late.mkdir(parents=True)
    data.mkdir()
    (data / 'file').touch()

    client.load('ns_inspect', isolation={'rootfs': str(rootfs)})

    def seen():
        return client.getjson(url='/?path=/late/file')['body']['FileExists']

    assert not seen(), 'not mounted'

    shared = host_shared(str(rootfs))

    subprocess.check_call(['mount', '--bind', str(data), str(late)])

    try:
        assert seen() == shared, 'mount of the host in the application'

        subprocess.check_call(['umount', str(late)])

        assert not seen(), 'unmount of the host in the application'

    finally:
        subprocess.call(['umount', '-l', str(late)], stderr=subprocess.DEVNULL)


def test_python_isolation_rootfs_missing(require, skip_alert, temp_dir):
    require({'privileged_user': True})

    # A missing rootfs is refused.  It is not created as root.  The conf
    # is sent directly: client.load() would create the rootfs.
    missing = Path(temp_dir) / 'missing'
    script_path = f'{option.test_dir}/python/empty'

    skip_alert(r'open rootfs', r'failed to apply', r'process .* exited')

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/empty"}},
            "applications": {
                "empty": {
                    "type": "python",
                    "processes": {"spare": 0},
                    "path": script_path,
                    "working_directory": script_path,
                    "module": "wsgi",
                    "isolation": {"rootfs": str(missing / 'r')},
                }
            },
        }
    )

    assert client.get()['status'] != 200, 'missing rootfs refused'
    assert not missing.exists(), 'missing rootfs not created'


def test_python_isolation_rootfs_credential_language_deps(
    is_su, require, temp_dir
):
    if not is_su:
        require(
            {'features': {'isolation': ['unprivileged_userns_clone', 'user']}}
        )
    else:
        require({'features': {'isolation': ['user']}})

    client.load('empty')

    # With "procfs" and "tmpfs" off the only mounts left are the language
    # dependencies, which this module always declares (auto/modules/python
    # emits at least the stdlib directory).  So the config must be refused,
    # naming "language_deps", and only "language_deps", as the automount to
    # switch off.
    resp = client.conf(
        {
            'rootfs': temp_dir,
            'namespaces': {'credential': True},
            'automount': {'procfs': False, 'tmpfs': False},
        },
        'applications/empty/isolation',
    )

    assert 'error' in resp, 'language_deps automount rejected'

    detail = resp.get('detail', '')

    assert '"language_deps": false' in detail, 'detail names the knob'
    assert 'procfs' not in detail, 'disabled procfs not named'
    assert 'tmpfs' not in detail, 'disabled tmpfs not named'
    assert '{"mount": true}' in detail, 'detail names mount'
    assert '"pid"' not in detail, 'no procfs, no PID namespace needed'

    # Nothing left to mount, so the very same config becomes valid.
    assert 'success' in client.conf(
        {
            'rootfs': temp_dir,
            'namespaces': {'credential': True},
            'automount': {
                'procfs': False,
                'tmpfs': False,
                'language_deps': False,
            },
        },
        'applications/empty/isolation',
    ), 'every automount off accepted'


def test_python_isolation_procfs(require, temp_dir):
    require({'privileged_user': True})

    isolation = {'rootfs': temp_dir, 'automount': {'procfs': False}}

    client.load('ns_inspect', isolation=isolation)

    assert not (
        client.getjson(url='/?path=/proc/self')['body']['FileExists']
    ), 'no /proc/self'

    isolation['automount']['procfs'] = True

    client.load('ns_inspect', isolation=isolation)

    assert client.getjson(url='/?path=/proc/self')['body'][
        'FileExists'
    ], '/proc/self'


def test_python_isolation_cgroup(require):
    require({'privileged_user': True, 'features': {'isolation': ['cgroup']}})

    def set_cgroup_path(path):
        isolation = {'cgroup': {'path': path}}
        client.load('empty', processes=1, isolation=isolation)

    set_cgroup_path('scope/python')

    cgroup_rel = Path(get_cgroup('empty'))
    assert cgroup_rel.parts[-2:] == ('scope', 'python'), 'cgroup rel'

    set_cgroup_path('/scope2/python')

    # Worker restarts asynchronously; poll until new cgroup is applied
    cgroup_abs = None
    for _ in range(50):
        try:
            cg = Path(get_cgroup('empty'))
            if cg.parts[-2:] == ('scope2', 'python'):
                cgroup_abs = cg
                break
        except Exception:
            pass
        time.sleep(0.1)

    assert cgroup_abs is not None, 'cgroup abs: worker did not restart with new path'
    assert cgroup_abs.parts[-2:] == ('scope2', 'python'), 'cgroup abs'

    assert len(cgroup_rel.parts) >= len(cgroup_abs.parts)


@pytest.mark.parametrize(
    'cgroup', [{'path': 'scope/python'}, None], ids=['path', 'no_path']
)
def test_python_isolation_cgroup_namespace(require, cgroup):
    require({'privileged_user': True, 'features': {'isolation': ['cgroup']}})

    isolation = {'namespaces': {'cgroup': True}}

    if cgroup is not None:
        isolation['cgroup'] = cgroup

    client.load('ns_inspect', isolation=isolation)

    ret = client.getjson(url='/?read=/proc/self/cgroup')

    content = ret['body']['FileContent']
    assert content is not None, 'read /proc/self/cgroup'
    assert [
        l for l in content.splitlines() if l.startswith('0::')
    ] == ['0::/'], 'cgroup namespace is rooted at the app cgroup'

    if cgroup is not None:
        # The view inside is "/" also when the process is not moved.
        assert Path(get_cgroup('ns_inspect')).parts[-2:] == (
            'scope',
            'python',
        ), 'app process is in the configured cgroup'


def test_python_isolation_cgroup_two(require):
    require({'privileged_user': True, 'features': {'isolation': ['cgroup']}})

    def set_two_cgroup_path(path, path2):
        script_path = f'{option.test_dir}/python/empty'

        assert 'success' in client.conf(
            {
                "listeners": {
                    "*:8080": {"pass": "applications/one"},
                    "*:8081": {"pass": "applications/two"},
                },
                "applications": {
                    "one": {
                        "type": "python",
                        "processes": 1,
                        "path": script_path,
                        "working_directory": script_path,
                        "module": "wsgi",
                        "isolation": {
                            'cgroup': {'path': path},
                        },
                    },
                    "two": {
                        "type": "python",
                        "processes": 1,
                        "path": script_path,
                        "working_directory": script_path,
                        "module": "wsgi",
                        "isolation": {
                            'cgroup': {'path': path2},
                        },
                    },
                },
            }
        )

    set_two_cgroup_path('/scope/python', '/scope/python')
    assert get_cgroup('one') == get_cgroup('two')

    set_two_cgroup_path('/scope/python', '/scope2/python')
    assert get_cgroup('one') != get_cgroup('two')


def test_python_isolation_cgroup_invalid(require):
    require({'privileged_user': True, 'features': {'isolation': ['cgroup']}})

    def check_invalid(path):
        script_path = f'{option.test_dir}/python/empty'
        assert 'error' in client.conf(
            {
                "listeners": {"*:8080": {"pass": "applications/empty"}},
                "applications": {
                    "empty": {
                        "type": "python",
                        "processes": {"spare": 0},
                        "path": script_path,
                        "working_directory": script_path,
                        "module": "wsgi",
                        "isolation": {
                            'cgroup': {'path': path},
                        },
                    }
                },
            }
        )

    check_invalid('')
    check_invalid('../scope')
    check_invalid('scope/../python')
    check_invalid('scope\0python')


def test_python_isolation_rootfs_invalid():
    def check_invalid(rootfs):
        script_path = f'{option.test_dir}/python/empty'
        assert 'error' in client.conf(
            {
                "listeners": {"*:8080": {"pass": "applications/empty"}},
                "applications": {
                    "empty": {
                        "type": "python",
                        "processes": {"spare": 0},
                        "path": script_path,
                        "working_directory": script_path,
                        "module": "wsgi",
                        "isolation": {
                            'rootfs': rootfs,
                        },
                    }
                },
            }
        )

    # empty / not absolute / slash-only (resolves to "/")
    check_invalid('')
    check_invalid('app/rootfs')
    check_invalid('/')
    check_invalid('//')
    check_invalid('///')

    # "." components only -> still "/"
    check_invalid('/.')
    check_invalid('/./')
    check_invalid('/./.')
    check_invalid('/././.')

    # ".." that collapses back to root
    check_invalid('/..')
    check_invalid('/../')
    check_invalid('/../..')
    check_invalid('/foo/..')
    check_invalid('/foo/bar/../..')
    check_invalid('/./foo/..')
    check_invalid('/foo/./..')
    check_invalid('/foo/../bar/..')
    check_invalid('/foo/../../bar/..')

    # embedded NUL would truncate the path at config time
    check_invalid('/app/rootfs\0/injected')


def test_python_isolation_rootfs_dotdot_valid(is_su, require, temp_dir):
    """A rootfs that lexically contains "."/".." but resolves to a real,
    non-root directory must be accepted (regression guard against the
    resolves-to-root normalizer over-rejecting legitimate paths).
    """
    isolation = {'rootfs': f'{temp_dir}/sub/..'}

    (Path(temp_dir) / 'sub').mkdir()

    if not is_su:
        require(
            {
                'features': {
                    'isolation': [
                        'unprivileged_userns_clone',
                        'user',
                        'mnt',
                        'pid',
                    ]
                }
            }
        )

        isolation['namespaces'] = {
            'mount': True,
            'credential': True,
            'pid': True,
        }

    client.load('ns_inspect', isolation=isolation)

    # The host path of temp_dir is outside the chroot (which resolves to
    # temp_dir via ".."), so it must not be visible inside -- proves the
    # ".." rootfs was accepted and confinement actually happened.
    assert not (
        client.getjson(url=f'/?path={temp_dir}')['body']['FileExists']
    ), 'rootfs with ".." is confined'


def test_python_isolation_idmap_range(is_su, require, wait_for_record):
    if not is_su:
        pytest.skip('requires root')

    require({'features': {'isolation': ['user']}})

    def check(option, name, value):
        entry = {'container': 0, 'host': 0, 'size': 1, name: value}

        return client.conf(
            {
                'app': {
                    'type': client.get_application_type(),
                    'processes': {'spare': 0},
                    'module': 'wsgi',
                    'isolation': {
                        'namespaces': {'credential': True},
                        option: [entry],
                    },
                }
            },
            'applications',
        )

    for option in ['uidmap', 'gidmap']:
        for name in ['container', 'host', 'size']:
            for value in [-1, 4294967296, 99999999999999]:
                # 1.37.3 accepted any number; 1.38 refuses these.
                resp = check(option, name, value)

                assert 'success' in resp, f'{option} {name} {value}'
                assert wait_for_record(
                    rf'\[warn\].+a deprecated value at '
                    rf'".+/{option}/0/{name}": The "{name}" number must be'
                ), f'{option} {name} warning'

        assert 'success' in check(option, 'size', 4294967295), f'{option} max'

    # The kernel takes such a number modulo 2**32, so the application works.
    idmap = [{'container': 0, 'host': 2**32, 'size': 2**32 - 1}]

    client.load(
        'empty',
        isolation={
            'namespaces': {'credential': True},
            'uidmap': idmap,
            'gidmap': idmap,
        },
    )

    assert client.get()['status'] == 200, 'host out of range'
