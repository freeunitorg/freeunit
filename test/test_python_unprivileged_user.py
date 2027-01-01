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


def popen_as(popen, uid, gid, prefix):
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
                *prefix,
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


@pytest.fixture
def run_as_user(monkeypatch, require, requires_restart):
    require({'privileged_user': True})

    if shutil.which('setpriv') is None:
        pytest.skip('requires setpriv(1)')

    try:
        user = pwd.getpwnam(USER)
        group = grp.getgrgid(user.pw_gid).gr_name

    except KeyError:
        pytest.skip(f'requires the user "{USER}"')

    def run(prefix=()):
        unit_stop()

        with monkeypatch.context() as context:
            context.setattr(
                subprocess,
                'Popen',
                popen_as(subprocess.Popen, user.pw_uid, user.pw_gid, prefix),
            )
            unit_run()

        return user, group

    return run


def check_worker(own, **kwargs):
    client.load('user_group', **kwargs)

    resp = client.getjson()

    assert resp['status'] == 200, f'status {kwargs}'
    assert resp['body']['UID'] == own.pw_uid, f'uid {kwargs}'
    assert resp['body']['GID'] == own.pw_gid, f'gid {kwargs}'


def test_python_unprivileged_own_user(run_as_user, skip_alert):
    user, group = run_as_user()

    check_worker(user, user=USER, group=group)

    # The default user is accepted, but does not change the user either.
    check_worker(user)

    # Another user or group still needs CAP_SETUID or CAP_SETGID.
    skip_alert(
        r'cannot set (user|group) "root"',
        r'start attempt produced no process',
    )

    client.load('user_group', user='root')
    assert client.get()['status'] == 503, 'another user is refused'

    client.load('user_group', user=USER, group='root')
    assert client.get()['status'] == 503, 'another group is refused'


def test_python_unprivileged_own_user_second_name(run_as_user, tmp_path):
    """Two names can have the same uid or gid.  Both name the own user."""

    if shutil.which('unshare') is None:
        pytest.skip('requires unshare(1)')

    user = pwd.getpwnam(USER)

    # unitd gets its own mount namespace, where the two files have one more
    # name.  The files of the host do not change.
    lines = {
        'passwd': f'unit-second:x:{user.pw_uid}:{user.pw_gid}::/:/bin/false',
        'group': f'unit-second:x:{user.pw_gid}:',
    }
    script = 'exec "$@"'

    for name, line in lines.items():
        copy = tmp_path / name
        text = Path(f'/etc/{name}').read_text(encoding='utf-8')
        copy.write_text(f'{text.rstrip()}\n{line}\n', encoding='utf-8')
        copy.chmod(0o644)
        script = f"mount --bind '{copy}' /etc/{name} && {script}"

    prefix = ['unshare', '--mount', '--', 'sh', '-c', script, 'sh']

    if subprocess.call([*prefix, 'true']) != 0:
        pytest.skip('requires a mount namespace')

    run_as_user(prefix)

    check_worker(user, user='unit-second')
    check_worker(user, user=USER, group='unit-second')
