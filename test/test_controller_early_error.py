"""A control request that is not processed gets an answer with the reason."""

import json
import socket

import pytest

from unit.control import Control
from unit.option import option

client = Control()


def request(data):
    """Returns the status and the error of the answer."""

    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(10)
        sock.connect(f'{option.temp_dir}/control.unit.sock')
        sock.sendall(data)

        answer = b''

        while True:
            try:
                part = sock.recv(4096)

            except ConnectionResetError:
                # unitd closed the connection with a part of the request
                # unread; the answer came before.
                break

            if not part:
                break

            answer += part

    assert answer, 'an answer'

    headers, body = answer.split(b'\r\n\r\n', 1)

    return int(headers.split()[1]), json.loads(body).get('error')


def get(length):
    """A request of this length."""

    start = b'GET /config HTTP/1.1\r\nHost: localhost\r\nX-Pad: '
    end = b'\r\n\r\n'

    return start + b'a' * (length - len(start) - len(end)) + end


@pytest.mark.parametrize('length', [1024, 1025, 4096, 8192])
def test_controller_early_error_headers(length):
    assert request(get(length))[0] == 200


@pytest.mark.parametrize('length', [8193, 65536])
def test_controller_early_error_headers_long(length):
    assert request(get(length)) == (431, 'Request headers are too long.')


@pytest.mark.parametrize(
    'line', ['garbage', 'GET /% HTTP/1.1', 'GET * HTTP/1.1']
)
def test_controller_early_error_invalid(line):
    status, error = request(f'{line}\r\nHost: localhost\r\n\r\n'.encode())

    assert (status, error) == (400, 'Invalid HTTP request.')


@pytest.mark.parametrize('length', ['-1', '', 'abc', '99999999999999999999'])
def test_controller_early_error_content_length(length):
    status, error = request(
        f'PUT /config HTTP/1.1\r\nContent-Length: {length}\r\n\r\n'.encode()
    )

    assert (status, error) == (400, 'Invalid Content-Length.')

    assert client.conf_get(), 'the control API works'
