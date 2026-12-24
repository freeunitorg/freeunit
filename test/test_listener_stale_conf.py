"""An old client connection must not break the lists of a later apply.

A replaced or deleted listener configuration lives while a connection still
uses it.  It stayed linked to the static lists of nxt_router.c, which the next
apply initialises and fills again.  If the connection closed during that
apply, the lists lost the live listeners.  The router had no record of them
then: they could not be changed or deleted, and their address stayed bound.
"""

import socket
import threading
import time

import pytest

from unit.control import Control
from unit import port as port_map

prerequisites = {}

client = Control()


def _conf(listeners, status, command=None):
    conf = {
        'listeners': {addr: {'pass': 'routes'} for addr in listeners},
        'routes': [{'action': {'return': status}}],
        'applications': {},
    }

    if command is not None:
        # The process ends without a READY message, so the apply fails.
        conf['applications']['slow'] = {
            'type': 'external',
            'executable': '/bin/sh',
            'arguments': ['-c', command],
        }

    return conf


def _busy(port):
    """Opens a connection with an unfinished request."""

    sock = socket.create_connection(('127.0.0.1', port), timeout=5)
    sock.sendall(b'GET / HTTP/1.1\r\nHost: localhost\r\n')
    time.sleep(0.3)

    return sock


def _failed_apply(conf, sock, close):
    """Applies a bad configuration; closes sock in the middle of it."""

    result = []
    thread = threading.Thread(target=lambda: result.append(client.conf(conf)))
    thread.start()

    time.sleep(1)

    if close:
        sock.close()

    thread.join(timeout=30)

    assert result and 'error' in result[0], 'the apply failed'


@pytest.mark.parametrize('close', [False, True])
def test_listener_stale_conf_keeping(skip_alert, close):
    skip_alert(r'failed to apply', r'exited with code', r'process .* exited')

    assert 'success' in client.conf(_conf(['*:8080'], 200))

    sock = _busy(port_map.port(8080))

    assert 'success' in client.conf(_conf(['*:8080'], 201))
    assert client.get()['status'] == 201

    _failed_apply(_conf(['*:8080'], 202, 'sleep 3; exit 1'), sock, close)

    assert client.get()['status'] == 201, 'old configuration'

    resp = client.conf(_conf(['*:8080'], 203))
    assert 'success' in resp, 'listener is known'
    assert client.get()['status'] == 203

    sock.close()


@pytest.mark.parametrize('close', [False, True])
def test_listener_stale_conf_deleting(skip_alert, close):
    skip_alert(r'failed to apply', r'exited with code', r'process .* exited')

    assert 'success' in client.conf(_conf(['*:8080', '*:8081'], 200))

    sock = _busy(port_map.port(8081))

    assert 'success' in client.conf(_conf(['*:8080'], 201))

    # 8080 is not in this configuration, so it waits in the deleting list.
    _failed_apply(_conf(['*:8082'], 202, 'sleep 3; exit 1'), sock, close)

    assert client.get()['status'] == 201, 'old configuration'

    assert 'success' in client.conf(_conf([], 203))

    with pytest.raises(ConnectionRefusedError):
        socket.create_connection(('127.0.0.1', port_map.port(8080)), 5)

    sock.close()
