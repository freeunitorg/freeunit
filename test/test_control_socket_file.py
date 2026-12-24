"""The control socket replaces a socket, but not a file with data."""

import os
import socket
import stat
from pathlib import Path

import pytest

from unit.unitd import Unitd


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def refused(unitd):
    unitd.start()
    assert unitd.process.wait(timeout=10) != 0, 'unitd did not start'


@pytest.mark.parametrize('suffix', ['', '.tmp'])
def test_control_socket_file_regular(unitd, suffix):
    path = Path(f'{unitd.control}{suffix}')
    path.write_text('data', encoding='utf-8')

    refused(unitd)

    assert path.read_text(encoding='utf-8') == 'data'
    assert f'"{path}" is a file with data' in unitd.read_log()


@pytest.mark.parametrize('suffix', ['', '.tmp'])
def test_control_socket_file_stale(unitd, suffix):
    """A socket that no process has is replaced."""

    with socket.socket(socket.AF_UNIX) as stale:
        stale.bind(f'{unitd.control}{suffix}')

    unitd.start()
    unitd.wait_for(lambda: answers(unitd), 'the control API answers')


@pytest.mark.parametrize('suffix', ['', '.tmp'])
def test_control_socket_file_empty(unitd, suffix):
    """An empty file has no data to lose: unitd starts, as before."""

    Path(f'{unitd.control}{suffix}').touch()

    unitd.start()
    unitd.wait_for(lambda: answers(unitd), 'the control API answers')


def test_control_socket_file_link(unitd):
    """A link is replaced, and the file that it names stays."""

    target = Path(unitd.dir) / 'target'
    target.write_text('data', encoding='utf-8')

    Path(unitd.control).symlink_to(target)

    unitd.start()
    unitd.wait_for(lambda: answers(unitd), 'the control API answers')

    assert stat.S_ISSOCK(os.lstat(unitd.control).st_mode)
    assert target.read_text(encoding='utf-8') == 'data'


def answers(unitd):
    try:
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(5)
            sock.connect(unitd.control)
            sock.sendall(b'GET / HTTP/1.0\r\n\r\n')
            return b'200 OK' in sock.recv(4096)

    except OSError:
        return False
