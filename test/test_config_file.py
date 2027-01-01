"""unitd started with "--config FILE".

The configuration comes from FILE, so a container can start unitd without a
writable state directory; a FILE that cannot run stops unitd with exit
status 1 instead of starting it empty.
"""

import errno
import json
import os
import re
import signal
import socket
import subprocess
import time
from pathlib import Path

import pytest

from unit import port as port_map
from unit.http import HTTP1
from unit.option import option
from unit.unitd import STOPPED_EARLY
from unit.unitd import Unitd
from unit.utils import public_dir
from unit.utils import waitforfiles

client = HTTP1()


@pytest.fixture
def unitd():
    instance = Unitd()
    instance.config = f'{instance.dir}/config.json'

    yield instance

    instance.stop()


def wait_listening(unitd):
    """Waits until the listener takes connections.  The socket file is there
    after the bind() of main, before the listen() of the router."""

    def connects():
        with socket.socket(socket.AF_UNIX) as sock:
            try:
                sock.connect(unitd.listener)

            except OSError:
                return False

        return True

    unitd.wait_for(connects, 'listener')


def start(unitd, conf, control=True):
    """Starts unitd on conf, written to unitd.config unless it is None."""
    if conf is not None:
        text = conf if isinstance(conf, str) else json.dumps(conf)
        Path(unitd.config).write_text(text, encoding='utf-8')

    unitd.start(
        '--config',
        unitd.config,
        pid='none',
        control=None if control else 'none',
    )


def test_config_file_no_control_no_pid_no_state(unitd):
    defaults = {path: path.exists() for path in unitd.default_paths().values()}

    start(unitd, unitd.returning(204), control=False)

    wait_listening(unitd)
    assert unitd.get()['status'] == 204, 'configuration from the file'

    assert unitd.process.poll() is None, 'running'
    assert not Path(unitd.state).exists(), 'state directory not created'
    assert sorted(p.name for p in Path(unitd.dir).iterdir()) == [
        'app.sock',
        'config.json',
        'stderr.log',
        'unit.log',
    ], 'no pid file and no control socket'

    # "none" must not fall back to the built-in paths either.
    for path, existed in defaults.items():
        assert path.exists() == existed, f'{path} untouched'


def test_config_file_utf8_bom(unitd):
    Path(unitd.config).write_bytes(
        b'\xef\xbb\xbf' + json.dumps(unitd.returning(204)).encode()
    )

    start(unitd, None)

    wait_listening(unitd)
    assert unitd.get()['status'] == 204, 'a BOM is skipped as by the API'


def test_config_file_ignores_state(unitd):
    Path(unitd.state).mkdir()
    Path(f'{unitd.state}/conf.json').write_text(
        json.dumps(unitd.returning(418)), encoding='utf-8'
    )

    start(unitd, unitd.returning(204))

    wait_listening(unitd)
    assert unitd.get()['status'] == 204, 'the file wins over conf.json'


def test_config_file_read_only_api(unitd):
    conf = unitd.returning(204)

    start(unitd, conf)

    assert waitforfiles(unitd.control), unitd.read_log()
    wait_listening(unitd)

    resp = unitd.get('/config', addr=unitd.control)
    assert resp['status'] == 200, 'GET /config'
    assert json.loads(resp['body']) == conf, 'GET returns the file'

    assert unitd.get('/status', addr=unitd.control)['status'] == 200, 'status'

    for method in ('PUT', 'POST', 'DELETE'):
        resp = client.http(
            method,
            url='/config/routes',
            body='[]',
            sock_type='unix',
            addr=unitd.control,
        )
        assert resp['status'] == 405, method
        assert 'read-only' in resp['body'], f'{method} body'

    assert unitd.get()['status'] == 204, 'configuration unchanged'


def child_pid(main_pid, name):
    """The pid of the child of main with this name, or None."""
    children = Path(f'/proc/{main_pid}/task/{main_pid}/children').read_text()

    for pid in children.split():
        try:
            cmdline = Path(f'/proc/{pid}/cmdline').read_bytes()

        except OSError:
            continue  # exited after "children" was read

        if name in cmdline:
            return int(pid)

    return None


def controller_pid(main_pid):
    """The pid of the controller child of main, or None."""
    return child_pid(main_pid, b'controller')


def control_get(unitd):
    """GET /config, or None while no controller answers."""
    try:
        resp = unitd.get('/config', addr=unitd.control)
    except OSError:
        return None

    return resp if resp['status'] == 200 else None


def test_config_file_controller_restart_keeps_config(unitd):
    conf = unitd.returning(204)

    start(unitd, conf)

    assert waitforfiles(unitd.control), unitd.read_log()
    wait_listening(unitd)

    old = controller_pid(unitd.process.pid)
    assert old is not None, 'controller'

    # A broken file must not reach the restarted controller.
    Path(unitd.config).write_text('{"listeners": ', encoding='utf-8')
    os.kill(old, signal.SIGKILL)

    unitd.wait_for(
        lambda: controller_pid(unitd.process.pid) not in (None, old),
        'controller not restarted',
    )

    assert unitd.process.poll() is None, 'unitd keeps running'

    resp = unitd.wait_for(lambda: control_get(unitd), 'no GET /config')

    assert json.loads(resp['body']) == conf, 'the checked configuration'
    assert unitd.get()['status'] == 204, 'still served'


def invalid_cases():
    """(conf, alert, modules); {config} and {dir} are filled in per test."""
    return [
        pytest.param(
            None,
            r'cannot read the configuration file "{config}"',
            {},
            id='missing',
        ),
        pytest.param(
            '{"listeners": ',
            r'the configuration file "{config}" is not valid JSON at '
            r'line 1, column \d+',
            {},
            id='json',
        ),
        pytest.param(
            {"listeners": {"*:7999": {"pass": "routes/missing"}}},
            r'the configuration file "{config}" is invalid at '
            r'"/listeners/\*:7999/pass"',
            {},
            id='invalid',
        ),
        pytest.param(
            {
                "listeners": {
                    "*:7999": {
                        "pass": "routes",
                        "tls": {"certificate": "missing"},
                    }
                },
                "routes": [],
            },
            r'the configuration file "{config}" is invalid at '
            r'"/listeners/\*:7999/tls/certificate": '
            r'Certificate "missing" is not found',
            {'openssl': 'any'},
            id='certificate',
        ),
        pytest.param(
            {
                "listeners": {"unix:{dir}/missing/x.sock": {"pass": "routes"}},
                "routes": [{"action": {"return": 204}}],
            },
            r'failed to apply the configuration file "{config}"',
            {},
            id='apply',
        ),
    ]


@pytest.mark.parametrize('conf, alert, modules', invalid_cases())
def test_config_file_invalid_exits(unitd, require, conf, alert, modules):
    if modules:
        require({'modules': modules})

    if isinstance(conf, dict):
        conf = json.loads(json.dumps(conf).replace('{dir}', unitd.dir))

    start(unitd, conf)

    assert unitd.process.wait(timeout=30) == 1, 'exit status'

    alert = alert.replace('{config}', re.escape(unitd.config))

    assert re.search(rf'\[alert\].+{alert}', unitd.read_log()), (
        unitd.read_log()
    )


def test_config_file_invalid_utf8_position(unitd):
    # A byte that is not valid UTF-8 comes before the syntax error.
    Path(unitd.config).write_bytes(b'{\n"a": "caf\xe9" "b": 1}')

    start(unitd, None)

    assert unitd.process.wait(timeout=30) == 1, 'exit status'
    assert re.search(
        r'\[alert\].+is not valid JSON at line 2, column 13:',
        unitd.read_log(),
    ), unitd.read_log()


def test_config_file_restart(unitd):
    """A change is an edited file and a restart.  The second unitd finds
    nothing of the first one in its way."""

    start(unitd, unitd.returning(204), control=False)

    wait_listening(unitd)
    assert unitd.get()['status'] == 204, 'the file'

    # What a container runtime does to stop unitd: SIGTERM to main alone.
    assert unitd.quit(signal.SIGTERM, group=False) == 0, 'exit status'
    assert not Path(unitd.listener).exists(), 'listener socket removed'

    start(unitd, unitd.returning(200), control=False)

    wait_listening(unitd)
    assert unitd.get()['status'] == 200, 'the edited file'

    assert unitd.alerts(skip=STOPPED_EARLY) == [], 'no alert so far'
    assert unitd.quit() == 0, 'exit status after SIGQUIT'

    assert unitd.alerts(skip=STOPPED_EARLY) == [], 'no alert in the two runs'
    assert sorted(p.name for p in Path(unitd.dir).iterdir()) == [
        'config.json',
        'stderr.log',
        'unit.log',
    ], 'nothing is left'


def test_config_file_router_restart(unitd):
    """The file configuration survives a router that is killed, with no
    control API to put it again."""

    start(unitd, unitd.returning(204), control=False)

    wait_listening(unitd)
    assert unitd.get()['status'] == 204, 'before'

    old = child_pid(unitd.process.pid, b'router')
    assert old is not None, 'router'

    # The restarted controller, were there one, must not read this.
    Path(unitd.config).write_text('{"listeners": ', encoding='utf-8')
    os.kill(old, signal.SIGKILL)

    unitd.wait_for(
        lambda: child_pid(unitd.process.pid, b'router') not in (None, old),
        'router not restarted',
    )

    def answered():
        try:
            return unitd.get()['status'] == 204

        except (OSError, pytest.fail.Exception):
            return False

    unitd.wait_for(answered, 'no answer after the restart of the router')

    assert unitd.process.poll() is None, 'unitd keeps running'

    alerts = unitd.alerts()
    assert len(alerts) == 1 and f'process {old} exited' in alerts[0], alerts

    assert unitd.quit() == 0, 'exit status'


def test_config_file_option_without_file(unitd):
    unitd.start('--config')

    assert unitd.process.wait(timeout=30) == 1, 'exit status'
    assert 'option "--config" requires filename' in unitd.read_log()


def daemons(unitd):
    """The main processes of this unitd binary whose command line has the
    directory of the test."""

    found = []

    for entry in Path('/proc').glob('[0-9]*'):
        try:
            cmdline = (entry / 'cmdline').read_bytes()

        except OSError:
            continue

        if unitd.unitd.encode() in cmdline and unitd.dir.encode() in cmdline:
            found.append(int(entry.name))

    return found


def kill_daemons(unitd, started):
    """A daemon is in a session of its own, where unitd.stop() does not look
    for it.  One that started may still be on its way there, so look for it
    more than once."""

    for _ in range(20 if started else 1):
        for pid in daemons(unitd):
            try:
                if os.getpgid(pid) == pid:
                    os.killpg(pid, signal.SIGKILL)
                else:
                    os.kill(pid, signal.SIGKILL)

            except ProcessLookupError:
                pass

        if started:
            time.sleep(0.1)


@pytest.mark.parametrize(
    'text, alert',
    [
        (None, r'cannot read the configuration file'),
        ('{"listeners": ', r'is not valid JSON at line 1, column \d+'),
    ],
    ids=['missing', 'json'],
)
def test_config_file_daemon_exit_status(unitd, text, alert):
    """The file is read before unitd becomes a daemon, so the caller of a
    daemon gets status 1 as well, and no daemon is left."""

    if text is not None:
        Path(unitd.config).write_text(text, encoding='utf-8')

    done = None

    try:
        done = subprocess.run(
            [
                unitd.unitd,
                '--config',
                unitd.config,
                '--modulesdir',
                f'{option.current_dir}/build/lib/unit/modules',
                '--statedir',
                unitd.state,
                '--pid',
                unitd.pid,
                '--log',
                unitd.log,
                '--control',
                'none',
                '--tmpdir',
                unitd.dir,
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            timeout=30,
            check=False,
        )

        assert done.returncode == 1, 'exit status'
        assert re.search(
            rf'\[alert\].+{alert}', done.stderr.decode()
        ), 'the reason is on stderr'
        assert daemons(unitd) == [], 'no daemon'

    finally:
        # Only a start that did not fail as it must can have left one.
        kill_daemons(unitd, started=done is None or done.returncode != 1)


def python_app(unitd, module='wsgi'):
    """A configuration with a Python application in the directory of unitd."""
    app = f'{unitd.dir}/app'
    os.mkdir(app)
    Path(app, 'wsgi.py').write_text(
        'def application(environ, start_response):\n'
        '    start_response("200 OK", [("Content-Length", "2")])\n'
        '    return [b"ok"]\n',
        encoding='utf-8',
    )
    public_dir(app)

    return {
        "listeners": {f"unix:{unitd.listener}": {"pass": "applications/app"}},
        "applications": {
            "app": {"type": "python", "path": app, "module": module}
        },
    }


def test_config_file_application(unitd, require):
    """The file is validated in the controller, which knows the modules."""

    require({'modules': {'python': 'any'}})

    start(unitd, python_app(unitd), control=False)

    wait_listening(unitd)
    assert unitd.get()['body'] == 'ok', 'application'

    assert unitd.alerts() == [], 'no alert'
    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts(skip=STOPPED_EARLY) == [], 'no alert at exit'


def test_config_file_application_cannot_start(unitd, require):
    """An application that cannot start ends unitd, and the log has what
    the application said."""

    require({'modules': {'python': 'any'}})

    start(unitd, python_app(unitd, module='no_such_module'), control=False)

    assert unitd.process.wait(timeout=30) == 1, 'exit status'

    log = unitd.read_log()

    assert 'no_such_module' in log, f'the reason of the application\n{log}'
    assert re.search(
        r'\[alert\].+failed to apply the configuration file '
        rf'"{re.escape(unitd.config)}"',
        log,
    ), log
    assert not Path(unitd.listener).exists(), 'no listener socket is left'


def test_config_file_module_not_built(unitd):
    """A file for another build of unitd: the alert names the application
    type, not only the file."""

    conf = unitd.returning(204)
    conf['applications'] = {
        "app": {"type": "no_such_language", "script": "/nonexistent"}
    }

    start(unitd, conf, control=False)

    assert unitd.process.wait(timeout=30) == 1, 'exit status'
    assert re.search(
        r'\[alert\].+is invalid at "/applications/app/type": .+'
        r'"no_such_language"',
        unitd.read_log(),
    ), unitd.read_log()


def test_config_file_port_in_use(unitd):
    """The most usual reason for a file that cannot be applied."""

    port = port_map.port(8081)
    conf = {
        "listeners": {f"127.0.0.1:{port}": {"pass": "routes"}},
        "routes": [{"action": {"return": 204}}],
    }

    with socket.socket() as busy:
        busy.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        busy.bind(('127.0.0.1', port))
        busy.listen()

        start(unitd, conf, control=False)

        assert unitd.process.wait(timeout=30) == 1, 'exit status'

    alerts = unitd.alerts()

    assert any(
        f'127.0.0.1:{port}' in line and os.strerror(errno.EADDRINUSE) in line
        for line in alerts
    ), f'the address and the reason\n{alerts}'


SECRET = 'S3cr3t-that-no-log-may-have'


def secret_cases():
    """Files that unitd refuses, each with a secret next to the mistake."""

    app = {
        "type": "external",
        "executable": "/nonexistent/app",
        "environment": {"DB_PASSWORD": SECRET},
    }

    return [
        pytest.param(
            '{"applications": {"app": {"environment": {"DB_PASSWORD": "'
            + SECRET
            + '" "NEXT": "x"}}}}',
            r'is not valid JSON at line 1, column \d+',
            id='json',
        ),
        pytest.param(
            {
                "listeners": {"*:7999": {"pass": "routes/missing"}},
                "applications": {"app": app},
            },
            r'is invalid at "/listeners/\*:7999/pass"',
            id='invalid',
        ),
        pytest.param(
            {
                "applications": {
                    "app": {**app, "environment": {"DB_PASSWORD": [SECRET]}}
                }
            },
            r'is invalid at "/applications/app/environment/DB_PASSWORD"',
            id='invalid-secret',
        ),
        pytest.param(
            {"applications": {"app": app}},
            r'failed to apply the configuration file',
            id='apply',
        ),
    ]


@pytest.mark.parametrize('conf, alert', secret_cases())
def test_config_file_invalid_keeps_secrets(unitd, conf, alert):
    """The reason of a refusal names the place, and never has the values of
    the file: the log of a container is read by more people than the file."""

    start(unitd, conf, control=False)

    assert unitd.process.wait(timeout=30) == 1, 'exit status'

    log = unitd.read_log()

    assert re.search(rf'\[alert\].+{alert}', log), log

    # A "--debug" build logs the configuration: that is what it is for.
    told = [
        line
        for line in log.splitlines()
        if SECRET in line and '[debug]' not in line
    ]
    assert told == [], 'the log has no value of the file'
