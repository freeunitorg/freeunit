"""The control socket can be an abstract UNIX socket: "--control unix:@name".

nxt_sockaddr_parse() accepted the address, and nxt_listen_socket_create()
then ran chmod() and chown() on the socket path.  An abstract socket has no
path, so unitd failed to start with 'chmod("") failed'.

An abstract socket has no file permissions either: every local process in
the network namespace can connect to it.  The peer credential check of the
controller is the only access control, and the last two tests are about it.
"""

import errno
import os
import platform
import stat
import uuid
from pathlib import Path

import pytest

from unit.unitd import TIMEOUT, nobody, raw, unitd

pytestmark = pytest.mark.skipif(
    platform.system() != 'Linux', reason='abstract sockets are Linux only'
)

OK = b'HTTP/1.1 200 '


@pytest.fixture
def abstract(unitd):
    def start(*args, **kwargs):
        # Abstract names are global in the network namespace.
        name = f'unit-test-{os.getpid()}-{uuid.uuid4().hex[:8]}'

        return unitd(*args, **{'control': f'\0{name}', **kwargs})

    return start


# --control-mode does not apply to an abstract socket: with it the start
# must not try the chmod() either.
@pytest.mark.parametrize(
    'args', [(), ('--control-mode', '0666')], ids=['default', 'mode']
)
def test_control_socket_abstract(abstract, args):
    unit = abstract(*args)

    assert raw(unit.control).startswith(OK), 'request'

    # The socket is in the abstract namespace: no file is made for it.
    sockets = [
        entry.name
        for entry in os.scandir(unit.dir)
        if stat.S_ISSOCK(entry.stat(follow_symlinks=False).st_mode)
    ]

    assert sockets == [], 'no socket file'

    assert unit.quit(group=False) == 0, 'exit status'

    # Neither the chmod() and chown() at the start nor the unlink() at
    # exit may be tried on the empty path of the socket.
    assert unit.alerts() == [], 'no alerts'


def test_control_socket_abstract_title(abstract):
    unit = abstract()

    # unitctl finds the control socket in the title of the main process.
    title = Path(f'/proc/{unit.process.pid}/cmdline').read_bytes()

    assert f'--control unix:@{unit.control[1:]}'.encode() in title, title


def test_control_socket_abstract_in_use(abstract):
    first = abstract()

    # The name is taken.  The second unitd fails to start and takes nothing
    # away from the first one.
    second = abstract(control=first.control, wait=False)

    assert second.process.wait(timeout=TIMEOUT) == 1, 'exit status'

    alerts = second.alerts()

    assert len(alerts) == 1, 'one alert'
    # The text of strerror() differs between libcs: glibc says "Address
    # already in use", musl says "Address in use".
    assert os.strerror(errno.EADDRINUSE) in alerts[0], 'reason'

    assert raw(first.control).startswith(OK), 'first unitd'


def test_control_socket_abstract_peer_rejected(abstract, is_su):
    if not is_su:
        pytest.skip('requires root')

    user = nobody()
    unit = abstract()

    # No file permissions stop the connect().  The peer credential check
    # closes the connection before the request is read.
    assert (
        raw(unit.control, peer=(user.pw_uid, user.pw_gid, [])) == b''
    ), 'unrelated user rejected'

    rejected = [
        line
        for line in unit.alerts()
        if f'rejecting connection from uid {user.pw_uid}' in line
    ]

    assert len(rejected) == 1, 'rejection logged'

    # There are no socket permissions to set here.  The alert has to name
    # what does accept a peer.
    assert '--control-user' in rejected[0], 'guidance, user'
    assert '--control-group' in rejected[0], 'guidance, group'

    assert raw(unit.control).startswith(OK), 'root'


def test_control_socket_abstract_peer_user(abstract, is_su):
    if not is_su:
        pytest.skip('requires root')

    user = nobody()

    # There is no file to chown: --control-user only adds the user to the
    # peers that the controller accepts.
    unit = abstract('--control-user', user.pw_name)

    assert raw(
        unit.control, peer=(user.pw_uid, user.pw_gid, [])
    ).startswith(OK), 'control user'
    assert raw(unit.control).startswith(OK), 'root'
