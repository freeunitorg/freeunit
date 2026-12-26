"""The body of a control request has the length that Content-Length gives."""

import socket
import time

import pytest

from unit.control import Control
from unit.option import option

client = Control()

PATH = '/config/settings/http/header_read_timeout'


@pytest.fixture(autouse=True)
def setup_method_fixture():
    assert 'success' in client.conf(
        {
            "settings": {"http": {"header_read_timeout": 5}},
            "listeners": {},
            "applications": {},
        }
    )


def put(*parts, length=None):
    """Sends the headers with the first part of the body in one write, and
    returns the status."""

    headers = f'PUT {PATH} HTTP/1.1\r\nHost: localhost\r\n'

    if length is not None:
        headers += f'Content-Length: {length}\r\n'

    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(10)
        sock.connect(f'{option.temp_dir}/control.unit.sock')
        sock.sendall(f'{headers}\r\n{parts[0]}'.encode())

        for part in parts[1:]:
            time.sleep(0.2)
            sock.sendall(part.encode())

        answer = b''

        while b'\r\n' not in answer:
            data = sock.recv(4096)
            assert data, 'an answer'
            answer += data

    return int(answer.split()[1])


def value():
    return client.conf_get('settings/http/header_read_timeout')


def test_controller_body_length_exact():
    assert put('12', length=2) == 200
    assert value() == 12


def test_controller_body_length_parts():
    assert put('1', '2', '34', length=4) == 200
    assert value() == 1234


def test_controller_body_length_rest(wait_for_record):
    assert put('8099', length=2) == 200
    assert value() == 80, 'only the body'
    assert wait_for_record(r'2 bytes after the end of a control request'), 'log'


def test_controller_body_length_pipeline():
    """The next request in the same write is not a part of the body."""

    assert put('12GET /config HTTP/1.1\r\n\r\n', length=2) == 200
    assert value() == 12


def test_controller_body_length_zero():
    assert put('77', length=0) == 400
    assert value() == 5, 'not changed'


def test_controller_body_length_none():
    """Without Content-Length unitd cannot know that the body is complete."""

    assert put('12') == 400
    assert value() == 5, 'not changed'


def test_controller_body_length_long():
    """A body that does not fit in the first buffer."""

    body = '3' + ' ' * 5000

    assert put(body[:10], body[10:], length=len(body)) == 200
    assert value() == 3
