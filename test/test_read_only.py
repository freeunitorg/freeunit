"""unitd on a read-only root file system.

A container with "readOnlyRootFilesystem" (Kubernetes) or "--read-only"
(Docker) can write only to its volumes.  unitd then runs in one of two ways:

- with "--config FILE", "--pid none" and "--control none" it writes nothing
  but the listener sockets, the log and the temporary files of large request
  bodies;
- with a state directory that has conf.json, as before 1.37.4.  That
  directory can be read-only too, and often is a mounted ConfigMap.

Each test starts a unitd in a mount namespace of its own, see
unit.unitd.read_only(): the directory of the test and "/" are read-only
there.  Two directories in it are the volumes: "sockets" for the listener
socket, which a container shares with its neighbours, and "volume" for the
rest.  A path that unitd may not write fails with EROFS, as it does in such
a container, for root too.

A start that fails must say why, where the operator looks: in the log, or on
stderr while the log is not open yet.
"""

import errno
import json
import os
import signal
import subprocess
import sys
from pathlib import Path

import pytest

from unit.http import HTTP1
from unit.unitd import STOPPED_EARLY
from unit.unitd import Unitd
from unit.unitd import can_read_only
from unit.unitd import read_only
from unit.utils import public_dir
from unit.utils import waitforfiles

client = HTTP1()

EROFS = f'({errno.EROFS}: {os.strerror(errno.EROFS)})'


@pytest.fixture
def unitd():
    if not can_read_only():
        pytest.skip('requires root that may mount in a new mount namespace')

    instance = Unitd()

    # The only directories that this unitd can write to.
    volume = f'{instance.dir}/volume'
    sockets = f'{instance.dir}/sockets'

    for path in (volume, sockets):
        os.mkdir(path)
        public_dir(path)

    instance.volume = volume
    instance.listener = f'{sockets}/app.sock'
    instance.control = f'{volume}/control.unit.sock'
    instance.pid = f'{volume}/unit.pid'
    instance.log = f'{volume}/unit.log'
    instance.tmp = volume

    instance.config = f'{instance.dir}/config.json'
    instance.namespace = read_only(instance.dir, writable=(volume, sockets))

    yield instance

    instance.stop()


def start(unitd, *args, **kwargs):
    unitd.start(*args, preexec_fn=unitd.namespace, **kwargs)


def write_state(unitd, conf, complete=True):
    """A state directory with conf.json.  A complete one has the directories
    that a unitd with a writable state directory makes at its first start."""

    state = Path(unitd.state)
    state.mkdir()
    (state / 'conf.json').write_text(json.dumps(conf), encoding='utf-8')

    if complete:
        (state / 'certs').mkdir(mode=0o700)
        (state / 'scripts').mkdir(mode=0o700)


def exit_status(unitd):
    return unitd.process.wait(timeout=30)


def written(unitd):
    """The files in the volumes: all that this unitd could write."""
    return sorted(
        str(path.relative_to(unitd.dir))
        for volume in ('sockets', 'volume')
        for path in Path(unitd.dir, volume).iterdir()
    )


def test_read_only_namespace(unitd):
    """The fixture itself: without it the tests below prove nothing.  It
    asks and does not write, so it leaves nothing where it is wrong."""

    probe = (
        'import os, sys\n'
        'for path in sys.argv[1:]:\n'
        '    read_only = bool(os.statvfs(path).f_flag & os.ST_RDONLY)\n'
        '    print(path, os.access(path, os.W_OK), read_only)\n'
    )

    paths = {
        '/': 'False True',
        unitd.dir: 'False True',
        unitd.volume: 'True False',
        f'{unitd.dir}/sockets': 'True False',
    }

    out = subprocess.run(
        [sys.executable, '-c', probe, *paths],
        preexec_fn=unitd.namespace,
        capture_output=True,
        text=True,
        check=True,
    ).stdout.splitlines()

    assert out == [f'{path} {state}' for path, state in paths.items()]

    # Only the namespace of the child was changed.
    assert os.access(unitd.dir, os.W_OK), 'the directory outside'
    assert not os.statvfs(unitd.dir).f_flag & os.ST_RDONLY


def test_read_only_config_file(unitd):
    """The start that 1.37.4 added for such a container."""

    assets = Path(unitd.dir, 'assets')
    assets.mkdir()
    (assets / 'index.html').write_text('static', encoding='utf-8')
    public_dir(str(assets))

    conf = {
        "listeners": {f"unix:{unitd.listener}": {"pass": "routes"}},
        "routes": [
            {"match": {"uri": "/status"}, "action": {"return": 204}},
            {"action": {"share": f"{assets}$uri"}},
        ],
    }
    Path(unitd.config).write_text(json.dumps(conf), encoding='utf-8')

    start(unitd, '--config', unitd.config, pid='none', control='none')

    assert waitforfiles(unitd.listener), f'listener\n{unitd.read_log()}'

    assert unitd.get('/status')['status'] == 204, 'return'
    assert unitd.get('/index.html')['body'] == 'static', 'share'

    assert written(unitd) == [
        'sockets/app.sock',
        'volume/unit.log',
    ], 'nothing else is written'

    assert unitd.alerts() == [], 'no alert'

    # SIGTERM to main alone: the stop of a container.
    assert unitd.quit(signal.SIGTERM, group=False) == 0, 'exit status'
    assert unitd.alerts(skip=STOPPED_EARLY) == [], 'no alert at exit'
    assert written(unitd) == ['volume/unit.log'], 'socket removed'


def test_read_only_config_file_application(unitd, require):
    require({'modules': {'python': 'any'}})

    app = f'{unitd.dir}/app'
    os.mkdir(app)
    Path(app, 'wsgi.py').write_text(
        'def application(environ, start_response):\n'
        '    body = str(len(environ["wsgi.input"].read())).encode()\n'
        '    start_response("200 OK", [("Content-Length", str(len(body)))])\n'
        '    return [body]\n',
        encoding='utf-8',
    )
    public_dir(app)

    conf = {
        "listeners": {f"unix:{unitd.listener}": {"pass": "applications/app"}},
        "applications": {
            "app": {
                "type": "python",
                "path": app,
                "working_directory": app,
                "module": "wsgi",
            }
        },
    }
    Path(unitd.config).write_text(json.dumps(conf), encoding='utf-8')

    start(unitd, '--config', unitd.config, pid='none', control='none')

    assert waitforfiles(unitd.listener), f'listener\n{unitd.read_log()}'

    assert unitd.get()['body'] == '0', 'application'

    # More than "body_buffer_size": the router keeps it in a temporary file
    # in "--tmpdir", which is the volume here.
    size = 1024 * 1024
    resp = client.post(
        sock_type='unix', addr=unitd.listener, body='x' * size
    )
    assert resp['status'] == 200, 'large body'
    assert resp['body'] == str(size), 'large body read'

    assert unitd.alerts() == [], 'no alert'
    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts(skip=STOPPED_EARLY) == [], 'no alert at exit'
    assert written(unitd) == ['volume/unit.log'], 'no file is left'


def test_read_only_state(unitd):
    """A read-only state directory, complete as a writable start leaves it:
    the way to run in such a container before "--config"."""

    conf = unitd.returning(204)
    write_state(unitd, conf)

    start(unitd)

    assert unitd.applied() == conf, 'control API'
    assert unitd.get()['status'] == 204, 'stored configuration runs'

    assert unitd.alerts() == [], 'no alert'

    # The configuration cannot be stored, and the answer says so.
    resp = client.put(
        url='/config/routes/0/action',
        body='{"return": 200}',
        sock_type='unix',
        addr=unitd.control,
    )
    assert resp['status'] == 500, 'update'
    assert 'store' in resp['body'], 'the reason of the refusal'

    alerts = unitd.alerts()
    assert any(
        unitd.state in line and EROFS in line for line in alerts
    ), f'the log names the state directory and the error\n{alerts}'
    assert any(
        'failed to store current configuration' in line for line in alerts
    ), f'and what failed\n{alerts}'

    assert unitd.process.poll() is None, 'unitd keeps running'
    assert unitd.get()['status'] in (200, 204), 'and serves'

    assert json.loads(
        Path(unitd.state, 'conf.json').read_text(encoding='utf-8')
    ) == conf, 'conf.json untouched'

    assert unitd.quit() == 0, 'exit status'


def test_read_only_state_configmap(unitd):
    """A state directory that is a mounted ConfigMap: conf.json alone, as a
    symbolic link to a file in a directory that is a symbolic link itself."""

    state = Path(unitd.state)
    data = state / '..2026_12_29_00_00_00.000000000'
    data.mkdir(parents=True)
    (data / 'conf.json').write_text(
        json.dumps(unitd.returning(204)), encoding='utf-8'
    )
    (state / '..data').symlink_to(data.name)
    (state / 'conf.json').symlink_to('..data/conf.json')

    start(unitd)

    unitd.applied()
    assert unitd.get()['status'] == 204, 'stored configuration runs'

    # unitd cannot make its certificate and script directories.  It says so
    # at alert level, at each start, and runs: so did 1.37.3.
    alerts = unitd.alerts()

    assert alerts, 'the missing directories are reported'
    assert all(
        'storage directory' in line for line in alerts
    ), f'no other alert\n{alerts}'

    assert unitd.quit() == 0, 'exit status'


def test_read_only_pid_file(unitd):
    """The pid file at its default path is on the read-only root.  unitd
    1.37.3 stayed in the foreground then, serving nothing, with no reason in
    its log."""

    pid = f'{unitd.dir}/unit.pid'
    write_state(unitd, unitd.returning(204))

    start(unitd, pid=pid)

    assert exit_status(unitd) == 1, 'exit status'

    alerts = unitd.alerts()

    assert len(alerts) == 1, alerts
    assert (
        f'unable to create the pid file: open("{pid}") failed {EROFS}'
        in alerts[0]
    ), 'the reason'

    assert written(unitd) == ['volume/unit.log'], 'no socket is left'


def test_read_only_pid_none(unitd):
    """ "--pid none" is the answer to the test above."""

    write_state(unitd, unitd.returning(204))

    start(unitd, pid='none')

    unitd.applied()
    assert unitd.get()['status'] == 204, 'running'

    assert written(unitd) == [
        'sockets/app.sock',
        'volume/control.unit.sock',
        'volume/unit.log',
    ], 'no pid file'

    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts() == [], 'no alert, at exit too'
    assert written(unitd) == ['volume/unit.log'], 'sockets removed'


def test_read_only_control_socket(unitd):
    """The control socket at its default path is on the read-only root."""

    control = f'{unitd.dir}/control.unit.sock'
    write_state(unitd, unitd.returning(204))

    start(unitd, control=f'unix:{control}')

    assert exit_status(unitd) == 1, 'exit status'

    alerts = unitd.alerts()

    assert len(alerts) == 1, alerts
    assert f'unix:{control}' in alerts[0], 'the address'
    assert f'failed {EROFS}' in alerts[0], 'the reason'

    assert written(unitd) == [], 'nothing is left'


def test_read_only_control_none(unitd):
    """ "--control none" is the answer to the test above."""

    write_state(unitd, unitd.returning(204))

    start(unitd, control='none')

    assert waitforfiles(unitd.listener), unitd.read_log()
    assert unitd.get()['status'] == 204, 'running'

    assert written(unitd) == [
        'sockets/app.sock',
        'volume/unit.log',
        'volume/unit.pid',
    ], 'no control socket'

    assert unitd.alerts() == [], 'no alert'
    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts(skip=STOPPED_EARLY) == [], 'no alert at exit'
    assert written(unitd) == ['volume/unit.log'], 'nothing is left'


def test_read_only_log(unitd):
    """The log at its default path is on the read-only root.  unitd cannot
    run, and nothing but stderr can say why."""

    unitd.log = f'{unitd.dir}/unit.log'
    write_state(unitd, unitd.returning(204))

    start(unitd)

    assert exit_status(unitd) == 1, 'exit status'

    stderr = Path(unitd.stderr).read_text(encoding='utf-8')

    assert unitd.log in stderr, 'stderr names the log file'
    assert EROFS in stderr, 'and the reason'


def test_read_only_log_exit_status(unitd):
    """The part of the test above that works: unitd does not stay."""

    unitd.log = f'{unitd.dir}/unit.log'
    write_state(unitd, unitd.returning(204))

    start(unitd)

    assert exit_status(unitd) == 1, 'exit status'
    assert written(unitd) == [], 'nothing is left'


def test_read_only_listener(unitd):
    """A listener socket in a directory that is not a volume: "--config"
    ends unitd, and the log has the address and the reason."""

    listener = f'{unitd.dir}/app.sock'
    conf = {
        "listeners": {f"unix:{listener}": {"pass": "routes"}},
        "routes": [{"action": {"return": 204}}],
    }
    Path(unitd.config).write_text(json.dumps(conf), encoding='utf-8')

    start(unitd, '--config', unitd.config, pid='none', control='none')

    assert exit_status(unitd) == 1, 'exit status'

    log = unitd.read_log()

    assert f'unix:{listener}' in log and EROFS in log, f'the reason\n{log}'
    assert (
        f'failed to apply the configuration file "{unitd.config}"' in log
    ), log


def test_read_only_tmpdir(unitd, require):
    """ "--tmpdir" is "/tmp" by default, which is read-only as well.  A
    request body that fits "body_buffer_size" needs no file there.  A larger
    one fails, and the log has the directory and the reason."""

    require({'modules': {'python': 'any'}})

    app = f'{unitd.dir}/app'
    os.mkdir(app)
    Path(app, 'wsgi.py').write_text(
        'def application(environ, start_response):\n'
        '    body = str(len(environ["wsgi.input"].read())).encode()\n'
        '    start_response("200 OK", [("Content-Length", str(len(body)))])\n'
        '    return [body]\n',
        encoding='utf-8',
    )
    public_dir(app)

    conf = {
        "listeners": {f"unix:{unitd.listener}": {"pass": "applications/app"}},
        "applications": {
            "app": {"type": "python", "path": app, "module": "wsgi"}
        },
    }
    Path(unitd.config).write_text(json.dumps(conf), encoding='utf-8')

    unitd.tmp = f'{unitd.dir}/tmp'
    os.mkdir(unitd.tmp)
    public_dir(unitd.tmp)

    start(unitd, '--config', unitd.config, pid='none', control='none')

    assert waitforfiles(unitd.listener), f'listener\n{unitd.read_log()}'

    resp = client.post(sock_type='unix', addr=unitd.listener, body='x' * 1024)
    assert resp['body'] == '1024', 'a small body needs no temporary file'

    assert unitd.alerts() == [], 'no alert so far'

    try:
        resp = client.post(
            sock_type='unix', addr=unitd.listener, body='x' * 1024 * 1024
        )
        status = resp.get('status')

    except OSError:
        # unitd may close the connection before it has read the body.
        status = None

    assert status != 200, 'a large body cannot be kept'

    alerts = unitd.wait_for(unitd.alerts, 'no alert for the large body')

    assert any(
        unitd.tmp in line and EROFS in line for line in alerts
    ), f'the log names the directory and the reason\n{alerts}'

    assert unitd.process.poll() is None, 'unitd keeps running'
    assert unitd.get()['body'] == '0', 'and serves'
