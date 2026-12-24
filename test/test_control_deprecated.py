"""1.37.4 warns about what 1.38 refuses at the control socket."""

import socket
from pathlib import Path

import pytest

from unit.control import Control
from unit.option import option
from unit.unitd import Unitd

client = Control()

PATH = '/config/settings/http/header_read_timeout'


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def answers(unitd):
    try:
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(5)
            sock.connect(unitd.control)
            sock.sendall(b'GET / HTTP/1.0\r\n\r\n')
            return b'200 OK' in sock.recv(4096)

    except OSError:
        return False


def put(body, length=None):
    """Sends the headers and the body in one write, returns the status."""

    headers = f'PUT {PATH} HTTP/1.1\r\nHost: localhost\r\n'

    if length is not None:
        headers += f'Content-Length: {length}\r\n'

    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(10)
        sock.connect(f'{option.temp_dir}/control.unit.sock')
        sock.sendall(f'{headers}\r\n{body}'.encode())

        return int(sock.recv(4096).split()[1])


@pytest.mark.parametrize('suffix', ['', '.tmp'])
def test_control_deprecated_file(unitd, suffix):
    path = Path(f'{unitd.control}{suffix}')
    path.write_text('data', encoding='utf-8')

    unitd.start()
    unitd.wait_for(lambda: answers(unitd), 'the control API answers')

    assert f'deprecated: "{path}" is a file with data' in unitd.read_log()


def test_control_deprecated_file_socket(unitd):
    """A socket that no process has is replaced without a warning."""

    with socket.socket(socket.AF_UNIX) as stale:
        stale.bind(unitd.control)

    unitd.start()
    unitd.wait_for(lambda: answers(unitd), 'the control API answers')

    assert 'deprecated' not in unitd.read_log()


@pytest.mark.parametrize('length, used', [(None, 2), (1, 2)])
def test_control_deprecated_body(wait_for_record, length, used):
    assert 'success' in client.conf(
        {
            "settings": {"http": {"header_read_timeout": 5}},
            "listeners": {},
            "applications": {},
        }
    )

    assert put('12', length) == 200, 'accepted, as before'
    assert client.conf_get('settings/http/header_read_timeout') == 12

    assert wait_for_record(
        rf'deprecated: a control request has a body of {used} bytes, '
        rf'but its Content-Length is {length or 0}'
    ), 'log'


def test_control_deprecated_body_exact(search_in_file):
    assert 'success' in client.conf(
        {"listeners": {}, "applications": {}, "settings": {}}
    )
    assert put('12', 2) in (200, 404)

    assert search_in_file(r'deprecated: a control request') is None


def test_control_deprecated_body_get(search_in_file):
    """GET has no body: the bytes after it are ignored in 1.37, too."""

    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(10)
        sock.connect(f'{option.temp_dir}/control.unit.sock')
        sock.sendall(b'GET /config HTTP/1.0\r\n\r\n\n')

        assert b'200 OK' in sock.recv(4096)

    assert search_in_file(r'deprecated: a control request') is None
