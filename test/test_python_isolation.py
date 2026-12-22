import re
import subprocess
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

from unit.applications.lang.python import ApplicationPython
from unit.option import option
from unit.utils import findmnt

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


def language_deps_mounts(temp_dir):
    # The stdlib bind mount lands at <rootfs><stdlib dir>, and auto/modules/
    # python picks that directory as the sys.path entry whose basename is
    # "pythonX.Y".  It is /usr/lib/pythonX.Y only when unit was built against
    # the system interpreter; a toolcache, venv or /usr/local build mounts a
    # different prefix, so match the stdlib directory rather than assuming one.
    return [
        line
        for line in findmnt().splitlines()
        if line.startswith(f'{temp_dir}/')
        and re.search(r'/python\d+\.\d+', line.split(' ')[0])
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

    assert not language_deps_mounts(temp_dir)
    assert client.get()['status'] != 200, 'disabled language_deps'
    assert not language_deps_mounts(temp_dir)

    isolation['automount']['language_deps'] = True

    client.load('empty', isolation=isolation)

    assert not language_deps_mounts(temp_dir)
    assert client.get()['status'] == 200, 'enabled language_deps'
    assert waitfor(
        lambda: bool(language_deps_mounts(temp_dir))
    ), 'language_deps mount'

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(
        lambda: not language_deps_mounts(temp_dir)
    ), 'language_deps unmount'


# The first component of a language_deps destination: "usr" for a distro
# Python, "opt" for a toolcache Python (as in CI).
LANG_DEPS_TOP = ('usr', 'opt')


def lang_deps_paths(temp_dir):
    # Return the language_deps destinations, relative to the rootfs.  They
    # come from the module build.  To find them, load the application once
    # with a rootfs that has no symlink, and read the mount table.
    rootfs = Path(temp_dir) / 'plain'
    rootfs.mkdir()

    client.load('empty', isolation={'rootfs': str(rootfs)})

    assert client.get()['status'] == 200, 'plain rootfs'
    assert waitfor(
        lambda: bool(language_deps_mounts(str(rootfs)))
    ), 'plain rootfs language_deps mount'

    paths = [
        Path(line.split(' ')[0]).relative_to(rootfs)
        for line in language_deps_mounts(str(rootfs))
    ]

    client.conf({"listeners": {}, "applications": {}})

    assert waitfor(
        lambda: not language_deps_mounts(str(rootfs))
    ), 'plain rootfs language_deps unmount'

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


def test_python_isolation_rootfs_symlinked_mount_dst_no_unmount(
    findall, require, skip_alert, temp_dir, wait_for_record
):
    require({'privileged_user': True})

    # When the prototype refuses a destination because of a symlink, it
    # must not unmount that destination.  The path goes through the
    # symlink, and without a mount namespace umount2() runs in the mount
    # namespace of unitd.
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
    # nxt_isolation_unmount_all() as root.  It too must not unmount through
    # the symlink.
    time.sleep(0.5)

    assert not findall(
        fr'\] \d+#\d+ umount2\({dst},'
    ), 'refused destination is not unmounted'


def wait_for_failed_prototype(rootfs, wait_for_record):
    # The prototype refuses <rootfs>/proc and exits.  The main process logs
    # the exit and unmounts in the same handler.
    found = wait_for_record(
        fr'\[alert\] (\d+)#\d+ mount destination '
        fr'{re.escape(str(rootfs))}/proc: ',
        wait=50,
    )
    assert found is not None, 'procfs destination refused'
    assert wait_for_record(fr'process {found.group(1)} exited')

    time.sleep(0.5)


def test_python_isolation_rootfs_symlinked_mount_dst_in_rootfs(
    require, skip_alert, temp_dir, wait_for_record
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

    def other_mounted():
        return any(
            line.split(' ')[0] == str(other) for line in findmnt().splitlines()
        )

    subprocess.check_call(['mount', '--bind', str(other), str(other)])

    try:
        assert other_mounted(), 'other mount'

        skip_alert(
            r'mount destination .*', r'failed to apply', r'process .* exited'
        )

        client.load('empty', isolation={'rootfs': str(rootfs)})
        client.get()

        wait_for_failed_prototype(rootfs, wait_for_record)

        assert other_mounted(), 'other mount stays'

    finally:
        subprocess.call(['umount', str(other)], stderr=subprocess.DEVNULL)


def test_python_isolation_rootfs_in_tree_link_unmount(
    findall, require, temp_dir
):
    require({'privileged_user': True})

    # As in a merged-usr rootfs, the path of a language_deps destination
    # goes through a link that stays in the rootfs.  The mount follows the
    # link, so the unmount must find the mount behind it.
    tops = lang_deps_tops(temp_dir)
    if not tops:
        pytest.skip('no language_deps destination under /usr or /opt')

    if not have_openat2(findall):
        pytest.skip('the mount refuses links without openat2()')

    rootfs = Path(temp_dir) / 'r'
    rootfs.mkdir()

    for top in tops:
        (rootfs / f'real_{top}').mkdir()
        (rootfs / top).symlink_to(f'real_{top}')

    client.load('empty', isolation={'rootfs': str(rootfs)})

    assert client.get()['status'] == 200, 'link in the rootfs'
    assert waitfor(
        lambda: bool(language_deps_mounts(str(rootfs)))
    ), 'language_deps mount'

    client.conf({"listeners": {}, "applications": {}})

    try:
        assert waitfor(
            lambda: not language_deps_mounts(str(rootfs))
        ), 'language_deps unmount'

    finally:
        for line in reversed(language_deps_mounts(str(rootfs))):
            subprocess.call(['umount', '-l', line.split(' ')[0]])


def test_python_isolation_rootfs_in_tree_link_removed(
    findall, require, skip_alert, temp_dir, wait_for_record
):
    require({'privileged_user': True})

    # The link is removed while the application runs.  Its mounts cannot be
    # found then, and this must be in the log.
    tops = lang_deps_tops(temp_dir)

    if not tops or not have_openat2(findall):
        pytest.skip('no destination behind a link')

    skip_alert(r'mount destination .* is gone')

    rootfs = Path(temp_dir) / 'r'
    rootfs.mkdir()

    for top in tops:
        (rootfs / f'real_{top}').mkdir()
        (rootfs / top).symlink_to(f'real_{top}')

    client.load('empty', isolation={'rootfs': str(rootfs)})
    assert client.get()['status'] == 200, 'link in the rootfs'

    for top in tops:
        (rootfs / top).unlink()

    client.conf({"listeners": {}, "applications": {}})

    try:
        assert wait_for_record(
            fr'mount destination {re.escape(str(rootfs))}/.* is gone, '
            r'its mount stays'
        ), 'mount that stays logged'

    finally:
        time.sleep(0.5)

        for line in reversed(findmnt().splitlines()):
            path = line.split(' ')[0]

            if path.startswith(f'{rootfs}/'):
                subprocess.call(['umount', '-l', path])


@pytest.mark.parametrize('link', [True, False])
def test_python_isolation_rootfs_restart_overlap(
    findall, link, require, temp_dir
):
    require({'privileged_user': True})

    # After a restart, the new prototype mounts over the mounts of the old
    # one, which waits for its last request.  When the old one exits, one
    # set of mounts must be left, and none after the application is removed.
    tops = lang_deps_tops(temp_dir)

    if link and (not tops or not have_openat2(findall)):
        pytest.skip('no destination behind a link')

    rootfs = Path(temp_dir) / 'r'
    rootfs.mkdir()

    if link:
        for top in tops:
            (rootfs / f'real_{top}').mkdir()
            (rootfs / top).symlink_to(f'real_{top}')

    def mounts():
        lines = Path('/proc/self/mountinfo').read_text().splitlines()
        points = [line.split(' ')[4] for line in lines]

        return sorted(p for p in points if p.startswith(f'{rootfs}/'))

    def request(delay):
        return client.get(
            headers={
                'Host': 'localhost',
                'X-Delay': delay,
                'Connection': 'close',
            }
        )['status']

    client.load(
        'requeue_count',
        processes={'max': 2, 'spare': 0},
        isolation={'rootfs': str(rootfs)},
    )

    try:
        assert request('0') == 200
        one = mounts()
        assert one, 'mounts'

        for _ in range(2):
            with ThreadPoolExecutor(1) as pool:
                late = pool.submit(request, '4')
                time.sleep(0.5)

                assert 'success' in client.conf_get(
                    '/control/applications/requeue_count/restart'
                )
                assert request('0') == 200, 'new prototype'
                assert len(mounts()) == 2 * len(one), 'overlap'

                assert late.result() == 200, 'old prototype'

            assert waitfor(lambda: mounts() == one), 'one set of mounts'
            assert request('0') == 200, 'after the old prototype'

        client.conf({"listeners": {}, "applications": {}})

        assert waitfor(lambda: not mounts()), 'no mounts'

    finally:
        for path in reversed(mounts()):
            subprocess.call(['umount', '-l', path])


def test_python_isolation_rootfs_restart_link_changed(
    findall, require, skip_alert, temp_dir, wait_for_record
):
    require({'privileged_user': True})

    # The link changes before the restart, so the mounts of the new prototype
    # are in another directory.  The exit of the old one must not touch them.
    tops = lang_deps_tops(temp_dir)

    if not tops or not have_openat2(findall):
        pytest.skip('no destination behind a link')

    skip_alert(r'mount destination .* is gone')

    rootfs = Path(temp_dir) / 'r'
    rootfs.mkdir()

    for top in tops:
        (rootfs / f'old_{top}').mkdir()
        (rootfs / f'new_{top}').mkdir()
        (rootfs / top).symlink_to(f'old_{top}')

    def mounts(name):
        return [
            line.split(' ')[0]
            for line in findmnt().splitlines()
            if line.startswith(f'{rootfs}/{name}')
        ]

    def request(delay):
        return client.get(
            headers={
                'Host': 'localhost',
                'X-Delay': delay,
                'Connection': 'close',
            }
        )['status']

    client.load(
        'requeue_count',
        processes={'max': 2, 'spare': 0},
        isolation={'rootfs': str(rootfs)},
    )

    try:
        with ThreadPoolExecutor(1) as pool:
            late = pool.submit(request, '4')
            time.sleep(1)

            for top in tops:
                (rootfs / top).unlink()
                (rootfs / top).symlink_to(f'new_{top}')

            assert 'success' in client.conf_get(
                '/control/applications/requeue_count/restart'
            )
            assert request('0') == 200, 'new prototype'

            new = mounts('new_')
            assert new, 'mounts of the new prototype'

            assert late.result() == 200, 'old prototype'

        assert wait_for_record(r'mount destination .* is gone'), 'alert'
        time.sleep(0.5)
        assert mounts('new_') == new, 'the new prototype keeps its mounts'

        client.conf({"listeners": {}, "applications": {}})
        assert waitfor(lambda: not mounts('new_')), 'no mounts'

    finally:
        for path in reversed(mounts('')):
            subprocess.call(['umount', '-l', path])


def test_python_isolation_rootfs_in_tree_link_other_mount(
    require, skip_alert, temp_dir, wait_for_record
):
    require({'privileged_user': True})

    # The prototype stops before it mounts the language_deps.  A mount of
    # the same source directory that was there before must stay.
    path = min(lang_deps_paths(temp_dir), key=lambda p: len(p.parts))

    rootfs = Path(temp_dir) / 'r'
    decoy = Path(temp_dir) / 'decoy'
    decoy.mkdir()
    rootfs.mkdir()
    (rootfs / 'proc').symlink_to('../decoy')

    other = rootfs / 'other' / path.relative_to(path.parts[0])
    other.mkdir(parents=True)
    (rootfs / path.parts[0]).symlink_to('other')

    subprocess.check_call(['mount', '--bind', f'/{path}', str(other)])

    try:
        skip_alert(
            r'mount destination .*', r'failed to apply', r'process .* exited'
        )

        client.load('empty', isolation={'rootfs': str(rootfs)})
        client.get()

        wait_for_failed_prototype(rootfs, wait_for_record)

        assert language_deps_mounts(str(rootfs)), 'other mount stays'

    finally:
        subprocess.call(['umount', str(other)], stderr=subprocess.DEVNULL)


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

    # A new user namespace without a new mount namespace cannot mount
    # anything.  With "procfs" and "tmpfs" off the only mounts left are the
    # language dependencies, which this module always declares (auto/modules/
    # python emits at least the stdlib directory), so the config still could
    # never start and must be refused -- naming "language_deps", and only
    # "language_deps", as the automount to switch off.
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
