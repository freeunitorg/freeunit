"""The controller process as the only source of the configuration.

The controller is more than the control API: it reads the stored
configuration, validates it and sends it to the router, also with
"--control none".  The router and the main process never read it for
themselves.  These tests hold that behaviour still while the control API is
separated from the core (issues #1059 and #1197).

Each test starts a unitd of its own.
"""

import json
import os
import signal
import socket
from pathlib import Path

import pytest

from unit.http import HTTP1
from unit.unitd import Unitd
from unit.utils import waitforfiles

client = HTTP1()

# The external application is this command.  It never tells unitd that it is
# ready, so a configuration that starts it is never applied.
SLEEP = '/bin/sleep'

pytestmark = pytest.mark.skipif(
    not Path('/proc/self/task').is_dir(), reason='needs /proc'
)


@pytest.fixture
def unitd():
    instance = Unitd()
    # unitd makes certs/ and scripts/ in it, but not the directory.
    Path(instance.state).mkdir()

    yield instance

    # The application that never gets ready does not read a QUIT either.
    if instance.process is not None and instance.process.poll() is None:
        for pid in descendants(instance.process.pid):
            if cmdline(pid).startswith(SLEEP):
                kill(pid)

    instance.stop()


def children(pid):
    try:
        text = Path(f'/proc/{pid}/task/{pid}/children').read_text()
    except OSError:
        return []

    return [int(child) for child in text.split()]


def descendants(pid):
    found = []

    for child in children(pid):
        found += [child, *descendants(child)]

    return found


def cmdline(pid):
    try:
        data = Path(f'/proc/{pid}/cmdline').read_bytes()
    except OSError:
        return ''

    return data.replace(b'\0', b' ').decode(errors='replace').strip()


def child(unitd, name):
    """The pid of the controller or the router, or None."""
    for pid in children(unitd.process.pid):
        if cmdline(pid) == f'unit: {name}':
            return pid

    return None


def kill(pid, sig=signal.SIGKILL):
    try:
        os.kill(pid, sig)
    except ProcessLookupError:
        pass


def kill_and_wait(unitd, name):
    """Kills the child and waits until main has started another one."""
    old = child(unitd, name)
    assert old is not None, name

    kill(old)

    unitd.wait_for(
        lambda: child(unitd, name) not in (None, old), f'no new {name}'
    )


def conf_json(unitd):
    return Path(f'{unitd.state}/conf.json')


def store(unitd, conf):
    """Writes conf to the state directory, past the control API."""
    conf_json(unitd).write_text(json.dumps(conf), encoding='utf-8')


def never_applied(unitd):
    """A valid configuration that the router never finishes to apply."""
    if not Path(SLEEP).exists():
        pytest.skip(f'no {SLEEP}')

    return {
        **unitd.returning(204),
        "applications": {
            "slow": {
                "type": "external",
                "executable": SLEEP,
                "arguments": ["1000"],
                "processes": 1,
            }
        },
    }


def wait_sleep(unitd):
    """The pid of the application, which shows that the router applies."""

    def find():
        for pid in descendants(unitd.process.pid):
            if cmdline(pid).startswith(SLEEP):
                return pid
        return None

    return unitd.wait_for(find, 'the application has not started')


def get_config(unitd):
    resp = unitd.get('/config', addr=unitd.control)
    assert resp['status'] == 200, 'GET /config'

    return json.loads(resp['body'])


def put(unitd, url, conf):
    return client.put(
        url=url,
        body=json.dumps(conf),
        sock_type='unix',
        addr=unitd.control,
    )


def status(unitd):
    """The status of the listener, or None when it does not answer."""
    try:
        return unitd.get()['status']
    except (OSError, KeyError):
        return None


def request(sock):
    sock.sendall(
        b'GET /config HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n'
    )


def response(sock):
    data = b''

    while chunk := sock.recv(4096):
        data += chunk

    head, _, body = data.partition(b'\r\n\r\n')

    return head.split(b'\r\n', 1)[0].decode(), body


def connect(unitd):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(10)
    sock.connect(unitd.control)

    return sock


def test_controller_restart_reads_state_again(unitd):
    unitd.start()

    assert waitforfiles(unitd.control), unitd.read_log()
    assert (
        put(unitd, '/config', unitd.returning(204))['status'] == 200
    ), 'PUT /config'
    assert unitd.get()['status'] == 204, 'applied'

    router = child(unitd, 'router')

    # The new controller must take this from the disk, and send it to the
    # router that runs.
    conf = unitd.returning(202)
    store(unitd, conf)

    kill_and_wait(unitd, 'controller')

    unitd.wait_for(lambda: status(unitd) == 202, 'conf.json not applied')

    assert get_config(unitd) == conf, 'the API shows it'
    assert child(unitd, 'router') == router, 'the router was not restarted'

    # The new controller stores as the old one did.
    assert (
        put(unitd, '/config/routes/0/action/return', 418)['status'] == 200
    ), 'PUT after the restart'
    assert unitd.get()['status'] == 418, 'applied after the restart'
    assert (
        json.loads(conf_json(unitd).read_text(encoding='utf-8'))
        == unitd.returning(418)
    ), 'stored after the restart'


def test_controller_restart_keeps_waiting_connection(unitd):
    # Main holds the listening socket too, so a connection that no controller
    # has accepted waits for the next one.
    store(unitd, unitd.returning(204))
    unitd.start()

    assert waitforfiles(unitd.listener, unitd.control), unitd.read_log()
    get_config(unitd)

    old = child(unitd, 'controller')
    inode = os.stat(unitd.control).st_ino

    kill(old, signal.SIGSTOP)

    with connect(unitd) as sock:
        request(sock)
        kill_and_wait(unitd, 'controller')
        line, body = response(sock)

    assert line == 'HTTP/1.1 200 OK', 'answered by the new controller'
    assert json.loads(body) == unitd.returning(204), 'configuration'
    assert os.stat(unitd.control).st_ino == inode, 'the same socket file'

    os.kill(unitd.process.pid, signal.SIGTERM)
    unitd.process.wait(timeout=30)

    assert not Path(unitd.control).exists(), 'main removes the socket file'


@pytest.mark.parametrize('name', ['controller', 'router'])
def test_controller_loads_config_without_control(unitd, name):
    store(unitd, unitd.returning(204))
    unitd.start(control='none')

    assert waitforfiles(unitd.listener), unitd.read_log()
    unitd.wait_for(lambda: status(unitd) == 204, 'conf.json not applied')

    assert child(unitd, 'controller') is not None, 'a controller runs'

    store(unitd, unitd.returning(202))
    kill_and_wait(unitd, name)

    # A new controller reads conf.json.  A new router gets what the
    # controller has in memory, and does not read the file.
    expected = 202 if name == 'controller' else 204

    unitd.wait_for(
        lambda: status(unitd) == expected, f'not {expected} after a restart'
    )

    assert not Path(unitd.control).exists(), 'no control socket'


def test_controller_no_answer_before_first_apply(unitd):
    store(unitd, never_applied(unitd))
    unitd.start()

    assert waitforfiles(unitd.control), unitd.read_log()
    app = wait_sleep(unitd)

    with connect(unitd) as sock:
        request(sock)
        sock.settimeout(1)

        with pytest.raises(socket.timeout):
            sock.recv(1)

        # The router gives up on the configuration when the process ends.
        kill(app)

        sock.settimeout(10)
        line, body = response(sock)

    assert line == 'HTTP/1.1 200 OK', 'answered after the first apply'
    assert json.loads(body)['listeners'] == {}, 'refused as a whole'


class ConfigurationLost(Exception):
    pass


# The controller takes the death of the router for a refusal of the
# configuration.  It then runs an empty one, sends that to the new router, and
# the next change of any part replaces conf.json.
@pytest.mark.xfail(
    strict=True,
    raises=ConfigurationLost,
    reason='a router that dies in an apply empties the configuration',
)
def test_controller_router_death_in_first_apply(unitd):
    conf = never_applied(unitd)
    store(unitd, conf)
    unitd.start()

    assert waitforfiles(unitd.control), unitd.read_log()

    app = wait_sleep(unitd)
    kill_and_wait(unitd, 'router')
    kill(app)

    with connect(unitd) as sock:
        request(sock)
        sock.settimeout(3)

        try:
            line, body = response(sock)
        except socket.timeout:
            # The controller waits for the new router to apply it.
            return

    assert line == 'HTTP/1.1 200 OK', 'GET /config'

    if json.loads(body) != conf:
        raise ConfigurationLost(body.decode())
