import shutil
import subprocess
from pathlib import Path

import pytest

from conftest import unit_instance
from conftest import unit_run
from conftest import unit_stop
from unit.applications.lang.python import ApplicationPython
from unit.option import option

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

CAPS = '+sys_admin,+sys_chroot'


def mounts(path):
    points = [
        line.split(' ')[4]
        for line in Path('/proc/self/mountinfo').read_text().splitlines()
    ]

    return [point for point in points if point.startswith(f'{path}/')]


def popen_no_setuid(popen):
    # Start unitd as "nobody" with the two capabilities that a rootfs needs,
    # and without CAP_SETUID and CAP_SETGID.
    def run(args, *rest, **kwargs):
        if not str(args[0]).endswith('/unitd'):
            return popen(args, *rest, **kwargs)

        temp_dir = Path(option.temp_dir)

        for path in (temp_dir, *temp_dir.iterdir()):
            path.chmod(0o777)

        if '--user' in args:
            args = args[: args.index('--user')]

        return popen(
            [
                'setpriv',
                '--reuid=65534',
                '--regid=65534',
                '--clear-groups',
                f'--inh-caps={CAPS}',
                f'--ambient-caps={CAPS}',
                '--',
                *args,
            ],
            *rest,
            **kwargs,
        )

    return run


def test_python_isolation_rootfs_no_setuid(
    monkeypatch, require, requires_restart
):
    """A "rootfs" is configured, and unitd is not root and cannot change the
    user of the application.  The application starts as the user of unitd,
    the main process stays, and no mount is on the host."""

    require({'privileged_user': True})

    if shutil.which('setpriv') is None:
        pytest.skip('requires setpriv(1)')

    unit_stop()

    with monkeypatch.context() as context:
        context.setattr(subprocess, 'Popen', popen_no_setuid(subprocess.Popen))
        unit_run()

    rootfs = Path(option.temp_dir) / 'r'
    rootfs.mkdir()
    rootfs.chmod(0o777)

    try:
        client.load('empty', isolation={'rootfs': str(rootfs)})

        assert client.get()['status'] == 200, 'rootfs without CAP_SETUID'

        assert not mounts(rootfs), 'no mount on the host'

        assert 'success' in client.conf({"listeners": {}, "applications": {}})

        # kill(pid, 0) would also succeed for a process that has crashed and
        # is not reaped.
        assert unit_instance['process'].poll() is None, 'main process stays'

    finally:
        # The cleanup of the temporary directory must not go through a bind
        # mount to the Python library of the host.
        for point in reversed(mounts(rootfs)):
            subprocess.call(['umount', '-l', point])
