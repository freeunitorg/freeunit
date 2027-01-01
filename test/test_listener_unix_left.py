import socket

import pytest

from conftest import unit_run
from conftest import unit_stop
from unit.control import Control
from unit.option import option

client = Control()


def conf(addr):
    return {
        "listeners": {f'unix:{addr}': {"pass": "routes"}},
        "routes": [{"action": {"return": 200}}],
        "applications": {},
    }


@pytest.fixture
def restart(requires_restart, skip_alert):
    """The server starts after the files that a test has made."""

    skip_alert(r'bind\(.*failed', r'failed to apply new conf')

    def start():
        unit_stop()
        unit_run()

    yield start

    unit_stop()


@pytest.mark.skipif(option.system != 'Linux', reason='requires Linux')
def test_listener_unix_left(restart, tmp_path):
    """A socket file that nothing listens on is replaced."""

    sock = tmp_path / 'left.sock'

    with socket.socket(socket.AF_UNIX) as left:
        left.bind(str(sock))

    restart()

    assert 'success' in client.conf(conf(sock)), 'configure'
    assert client.get(sock_type='unix', addr=str(sock))['status'] == 200


def test_listener_unix_left_in_use(restart, tmp_path):
    """The socket of a live server and a file of another type stay."""

    sock = tmp_path / 'used.sock'
    file = tmp_path / 'file'
    file.write_text('text')

    with socket.socket(socket.AF_UNIX) as used:
        used.bind(str(sock))
        used.listen(1)
        inode = sock.stat().st_ino

        restart()

        # Nothing accepts the connections, so the queue gets full.

        for i in range(4):
            assert 'error' in client.conf(conf(sock)), f'in use {i}'

        assert sock.stat().st_ino == inode, 'the same socket'

    assert 'error' in client.conf(conf(file)), 'file'
    assert file.read_text() == 'text', 'the file stays'


def test_listener_unix_left_not_listening(restart, tmp_path):
    """A server that has started later can have bound its socket and not
    called listen() yet."""

    sock = tmp_path / 'bound.sock'

    restart()

    with socket.socket(socket.AF_UNIX) as bound:
        bound.bind(str(sock))
        inode = sock.stat().st_ino

        assert 'error' in client.conf(conf(sock)), 'in use'
        assert sock.stat().st_ino == inode, 'the same socket'
