"""unitd starts again after an end that removed nothing.

SIGKILL, the OOM killer or a lost node end unitd with no chance to remove
its pid file and its sockets.  In a container they are often on a volume
that outlives the container, such as an "emptyDir" that is shared with a
sidecar, and the next unitd finds them.

A socket file with no listener behind it is not a socket in use.  unitd
replaces such a socket file, of the control API and of a listener.

Each test starts a unitd of its own, ends all its processes at once with
SIGKILL, and starts the next one in the same directory.
"""

import glob
import json
import os
import signal
import socket
import subprocess
from pathlib import Path

import pytest

from unit import port as port_map
from unit.http import HTTP1
from unit.unitd import Unitd
from unit.utils import waitforsocket

client = HTTP1()


@pytest.fixture
def unitd():
    instance = Unitd()
    instance.config = f'{instance.dir}/config.json'

    yield instance

    instance.stop()


def write_state(unitd, conf):
    Path(unitd.state).mkdir(exist_ok=True)
    Path(unitd.state, 'conf.json').write_text(
        json.dumps(conf), encoding='utf-8'
    )


def kill(unitd):
    """Ends every process of unitd at once: nothing is cleaned up."""
    assert unitd.quit(signal.SIGKILL) == -signal.SIGKILL, 'killed'

    # quit() waits for main only.  A router that is still ending holds the
    # listener, takes a connection and resets it.
    unitd.wait_for(lambda: not running(unitd.process.pid), 'processes left')


def running(group):
    """True while a thread of this process group has not ended."""
    try:
        os.killpg(group, 0)

    except ProcessLookupError:
        return False

    # killpg() counts zombies too, so look at the threads in /proc.
    # glob.glob() skips a process that ends during the scan.  Path.glob()
    # does that only on newer Python.
    entries = glob.glob('/proc/[0-9]*/task/[0-9]*/stat')

    for entry in entries:
        try:
            stat = Path(entry).read_text(errors='ignore')

        except OSError:
            continue

        # After the last ")": the state, the parent and the group.
        fields = stat[stat.rfind(')') + 1 :].split()

        if int(fields[2]) == group and fields[0] not in ('Z', 'X'):
            return True

    if entries:
        return False

    # Without the Linux /proc layout, ask ps.  A zombie has the state "Z".
    output = subprocess.check_output(
        ['ps', '-A', '-o', 'pgid=', '-o', 'state='], text=True, timeout=10
    )

    return any(
        fields[0] == str(group) and not fields[1].startswith('Z')
        for fields in map(str.split, output.splitlines())
    )


def test_unclean_exit_control_socket(unitd):
    Path(unitd.state).mkdir()

    unitd.start()
    unitd.applied()

    first = Path(unitd.pid).read_text(encoding='utf-8')

    kill(unitd)

    assert Path(unitd.control).is_socket(), 'the control socket is left'
    assert Path(unitd.pid).read_text(encoding='utf-8') == first, 'pid file'

    unitd.start()

    assert unitd.applied() == {
        "listeners": {},
        "routes": [],
        "applications": {},
    }, 'the control API of the second unitd'

    assert (
        Path(unitd.pid).read_text(encoding='utf-8')
        == f'{unitd.process.pid}\n'
    ), 'the pid file is written again'

    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts() == [], 'no alert'
    assert not Path(unitd.control).exists(), 'control socket removed'
    assert not Path(unitd.pid).exists(), 'pid file removed'


def test_unclean_exit_control_socket_temporary(unitd):
    """unitd binds "<socket>.tmp" and renames it.  A killed start can leave
    that name as well."""

    Path(unitd.state).mkdir()

    with socket.socket(socket.AF_UNIX) as left:
        left.bind(f'{unitd.control}.tmp')

    assert Path(f'{unitd.control}.tmp').is_socket()

    unitd.start()
    unitd.applied()

    assert not Path(f'{unitd.control}.tmp').exists(), 'no temporary name'

    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts() == [], 'no alert'


def test_unclean_exit_control_socket_in_use(unitd):
    """A control socket with a unitd behind it is not taken over, and the
    start that fails does not remove it."""

    Path(unitd.state).mkdir()

    unitd.start()
    unitd.applied()

    second = Unitd()

    try:
        Path(second.state).mkdir()
        second.start(control=f'unix:{unitd.control}')

        assert second.process.wait(timeout=30) == 1, 'exit status'

        alerts = second.alerts()

        assert len(alerts) == 1, alerts
        assert unitd.control in alerts[0], 'the address'
        assert 'socket already in use' in alerts[0], 'the reason'

        assert not Path(second.pid).exists(), 'no pid file'

    finally:
        second.stop()

    assert Path(unitd.control).is_socket(), 'the socket of the first'
    unitd.applied()

    assert unitd.quit() == 0, 'exit status of the first'
    assert unitd.alerts() == [], 'no alert of the first'


def test_unclean_exit_tcp_listener(unitd):
    """A TCP listener leaves no file: the next unitd binds it at once."""

    port = port_map.port(8081)
    conf = {
        "listeners": {f"127.0.0.1:{port}": {"pass": "routes"}},
        "routes": [{"action": {"return": 204}}],
    }
    write_state(unitd, conf)

    def get():
        return client.get(port=port)['status']

    unitd.start()
    waitforsocket(port)
    assert get() == 204, 'first'

    kill(unitd)

    unitd.start()
    unitd.applied()
    waitforsocket(port)
    assert get() == 204, 'second'

    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts() == [], 'no alert'


def test_unclean_exit_abstract_listener(unitd):
    """Neither does an abstract socket."""

    if not os.path.exists('/proc/net/unix'):
        pytest.skip('abstract sockets are a Linux feature')

    name = f'unit-test-unclean-{os.getpid()}'
    conf = {
        "listeners": {f"unix:@{name}": {"pass": "routes"}},
        "routes": [{"action": {"return": 204}}],
    }
    write_state(unitd, conf)

    def get():
        return unitd.get(addr=f'\0{name}')['status']

    unitd.start()
    unitd.applied()
    assert get() == 204, 'first'

    kill(unitd)

    unitd.start()
    unitd.applied()
    assert get() == 204, 'second'

    assert unitd.quit() == 0, 'exit status'
    assert unitd.alerts() == [], 'no alert'


def start_twice(unitd, *args, **kwargs):
    """Starts unitd, kills it, and starts it again on what it left."""

    unitd.start(*args, **kwargs)

    # The socket file is there after the bind() of main, before the listen()
    # of the router.
    def connects():
        with socket.socket(socket.AF_UNIX) as sock:
            try:
                sock.connect(unitd.listener)

            except OSError:
                return False

        return True

    unitd.wait_for(connects, 'listener')
    assert unitd.get()['status'] == 204, 'first'

    kill(unitd)

    assert Path(unitd.listener).is_socket(), 'the listener socket is left'

    unitd.start(*args, **kwargs)


def test_unclean_exit_listener_socket(unitd):
    """With a state directory the second unitd replaces the socket file,
    applies the stored configuration and answers on the listener."""

    write_state(unitd, unitd.returning(204))

    start_twice(unitd)

    conf = unitd.applied()

    assert conf.get('listeners'), f'the stored configuration\n{unitd.alerts()}'
    assert unitd.get()['status'] == 204, 'second'


def test_unclean_exit_listener_socket_config_file(unitd):
    """With "--config" the second unitd replaces the socket file, too, and
    does not exit: a failed bind() would end it at each start."""

    Path(unitd.config).write_text(
        json.dumps(unitd.returning(204)), encoding='utf-8'
    )

    start_twice(unitd, '--config', unitd.config, pid='none', control='none')

    def answered():
        if unitd.process.poll() is not None:
            pytest.fail(
                f'unitd exited with {unitd.process.returncode}\n'
                f'{unitd.alerts()}'
            )

        try:
            return unitd.get()['status'] == 204

        except (OSError, pytest.fail.Exception):
            return False

    unitd.wait_for(answered, 'no answer from the listener')
