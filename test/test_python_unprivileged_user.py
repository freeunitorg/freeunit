"""An unprivileged unitd runs its applications as the user it runs as.
An application that names that user must start, also when it is not the
default user of unitd (the --user option or the build default).  This is
what a Kubernetes pod does with any runAsUser but the default user of the
image."""
import pwd
import grp
import shutil
import subprocess
from pathlib import Path

import pytest

from conftest import unit_run
from conftest import unit_stop
from unit.applications.lang.python import ApplicationPython
from unit.option import option

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

USER = 'daemon'


def popen_as(popen, uid, gid):
    # Start unitd as USER, without any capability.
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
                f'--reuid={uid}',
                f'--regid={gid}',
                '--clear-groups',
                '--inh-caps=-all',
                '--bounding-set=-all',
                '--',
                *args,
            ],
            *rest,
            **kwargs,
        )

    return run


def test_python_unprivileged_own_user(
    monkeypatch, require, requires_restart, skip_alert
):
    require({'privileged_user': True})

    if shutil.which('setpriv') is None:
        pytest.skip('requires setpriv(1)')

    try:
        user = pwd.getpwnam(USER)
        group = grp.getgrgid(user.pw_gid).gr_name

    except KeyError:
        pytest.skip(f'requires the user "{USER}"')

    unit_stop()

    with monkeypatch.context() as context:
        context.setattr(
            subprocess,
            'Popen',
            popen_as(subprocess.Popen, user.pw_uid, user.pw_gid),
        )
        unit_run()

    client.load('empty', user=USER, group=group)

    assert client.get()['status'] == 200, 'own user and group'

    # Another user still needs CAP_SETUID.
    skip_alert(r'cannot set user "root"', r'start attempt produced no process')

    assert 'success' in client.conf('"root"', 'applications/empty/user')

    assert client.get()['status'] == 503, 'another user is refused'
