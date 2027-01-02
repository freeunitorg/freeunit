"""The control socket ("--control") and the status socket ("--status") as
sockets: what both have in common.

main makes both with nxt_runtime_controller_socket() before it starts the
other processes, and the controller serves both.  The address forms, the
mode and the owner of the socket file, its removal and the descriptors are
the same for both, so each test here runs for both.

What they serve is not the same.  The control socket serves the whole API
to the peers that it trusts, the status socket "GET /status" and
"GET /metrics" to every peer that can connect: see test_status_socket.py,
and test_control_socket_*.py for what only the control socket does.
"""

import json
import os
import signal
import stat
import time
from pathlib import Path

import pytest

from unit.option import option
from unit.unitd import TIMEOUT, free_port, nobody, nogroup, req, unitd

KINDS = ['control', 'status']

# The answers of each socket to GET /status, GET /config and PUT /config.
API = {'control': [200, 200, 200], 'status': [200, 404, 405]}


def api(addr):
    return [
        req(method, url, addr, body)['status']
        for method, url, body in (
            ('get', '/status', b''),
            ('get', '/config', b''),
            ('put', '/config', '{}'),
        )
    ]


@pytest.mark.parametrize('kind', KINDS)
def test_socket_tcp(unitd, kind):
    """Either socket can be a TCP address and serves its own API there."""
    addr = ('127.0.0.1', free_port())

    unitd(**{kind: addr})

    assert api(addr) == API[kind], 'API'


@pytest.mark.parametrize(
    'args, control, status',
    [
        ((), 0o600, 0o600),
        (('--control-mode', '0660'), 0o660, 0o600),
        (('--status-mode', '0660'), 0o600, 0o660),
    ],
    ids=['default', *KINDS],
)
def test_socket_mode(unitd, args, control, status):
    unit = unitd(*args, status=True)

    assert stat.S_IMODE(os.stat(unit.control).st_mode) == control, 'control'
    assert stat.S_IMODE(os.stat(unit.status).st_mode) == status, 'status'


@pytest.mark.parametrize('kind, other', [KINDS, KINDS[::-1]], ids=KINDS)
def test_socket_user_group(unitd, is_su, kind, other):
    """The owner options of one socket do not change the other one."""
    if not is_su:
        pytest.skip('requires root')

    user, group = nobody(), nogroup()

    unit = unitd(
        f'--{kind}-user',
        user.pw_name,
        f'--{kind}-group',
        group.gr_name,
        status=True,
    )

    st = os.stat(getattr(unit, kind))
    assert st.st_uid == user.pw_uid, f'{kind} user'
    assert st.st_gid == group.gr_gid, f'{kind} group'

    st = os.stat(getattr(unit, other))
    assert st.st_uid == 0, f'{other} user is not affected'
    assert st.st_gid == 0, f'{other} group is not affected'


def test_sockets_removed_on_exit(unitd):
    unit = unitd(status=True)

    assert unit.quit(group=False) == 0, 'exit status'

    assert not Path(unit.status).exists(), 'status socket removed'
    assert not Path(unit.control).exists(), 'control socket removed'


@pytest.mark.parametrize('kind', KINDS)
def test_socket_failed_start(unitd, kind):
    """A start that fails on either socket leaves no socket file."""
    unit = unitd(
        f'--{kind}-user', 'no-such-user-of-unit', status=True, wait=False
    )

    assert unit.process.wait(timeout=TIMEOUT) != 0, 'refused'
    assert not Path(unit.status).exists(), 'status socket file'
    assert not Path(unit.control).exists(), 'control socket file'


def processes(pgid):
    """The /proc entries of the processes of the group pgid, by title."""
    found = {}

    for entry in Path('/proc').iterdir():
        try:
            fields = (entry / 'stat').read_text().rsplit(')', 1)[1].split()
            title = (entry / 'cmdline').read_bytes().decode()
        except (OSError, IndexError):
            continue

        # A zombie has no title.
        if title and int(fields[2]) == pgid:
            found[title.split('\0')[0].strip()] = entry

    return found


def holds(proc, inode):
    for fd in (proc / 'fd').iterdir():
        try:
            if os.readlink(fd) == f'socket:[{inode}]':
                return True
        except OSError:
            pass

    return False


def wait_for(done):
    deadline = time.monotonic() + TIMEOUT

    while not done():
        assert time.monotonic() < deadline, 'timeout'
        time.sleep(0.1)


@pytest.mark.skipif(option.system != 'Linux', reason='/proc is Linux only')
@pytest.mark.parametrize('state', ['start', 'respawn', 'application'])
def test_sockets_fd(unitd, require, state):
    """Only main and the controller hold the listening sockets.  main keeps
    them for a controller that it starts again, which serves both as the
    first one did.  An application must not have them: it could answer in
    place of the controller."""
    if state == 'application':
        require({'modules': {'python': 'any'}})

    unit = unitd(status=True)
    main = unit.process.pid

    if state == 'respawn':
        old = processes(main)['unit: controller']
        os.kill(int(old.name), signal.SIGKILL)

        wait_for(
            lambda: processes(main).get('unit: controller') not in (None, old)
        )

    for kind in KINDS:
        assert api(getattr(unit, kind)) == API[kind], f'{kind} API'

    if state == 'application':
        conf = {
            'applications': {
                'app': {
                    'type': 'python',
                    'processes': 1,
                    'path': f'{option.test_dir}/python/empty',
                    'module': 'wsgi',
                }
            }
        }

        resp = req('put', '/config', unit.control, json.dumps(conf))
        assert resp['status'] == 200, resp['body']

        wait_for(lambda: 'unit: "app" application' in processes(main))

    procs = processes(main)
    assert {'unit: controller', 'unit: router'} <= procs.keys(), 'processes'

    rows = Path(f'/proc/{main}/net/unix').read_text().splitlines()[1:]

    for path in (unit.control, unit.status):
        # The socket is bound to "<path>.tmp" and then renamed.  The flag
        # is SO_ACCEPTCON: the socket listens.
        inodes = [
            row.split()[6]
            for row in rows
            if row.endswith((f' {path}', f' {path}.tmp'))
            and int(row.split()[3], 16) & 0x10000
        ]
        assert len(inodes) == 1, f'listening socket {path}'

        for title, proc in procs.items():
            keeps = title.startswith(('unit: main', 'unit: controller'))
            assert holds(proc, inodes[0]) == keeps, f'{title}: {path}'


@pytest.mark.parametrize('config', [False, True], ids=['state', 'config'])
def test_status_socket_without_control(unitd, tmp_path, config):
    """The status socket needs no control socket: "--control none" opens
    only the first one, also when a file has the configuration."""
    addr = ('127.0.0.1', free_port())
    args = ()

    if config:
        path = tmp_path / 'config.json'
        path.write_text('{"listeners": {}}', encoding='utf-8')
        args = ('--config', str(path))

    unit = unitd(*args, control='none', pid='none', status=addr)

    assert api(addr) == API['status'], 'API'
    assert req('get', '/metrics', addr)['status'] == 200, 'metrics'
    assert not Path(unit.control).exists(), 'no control socket'

    assert unit.quit(group=False) == 0, 'exit status'
    assert unit.alerts() == [], 'no alerts'
