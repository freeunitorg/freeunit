import socket
import time

import pytest
from conftest import pid_by_name

from unit import port as port_map
from unit.applications.tls import ApplicationTLS

prerequisites = {'modules': {'openssl': 'any'}}

client = ApplicationTLS()

ITERATIONS = 40

# Many certificates make the release of the TLS configuration longer.
CERTIFICATES = 30


def _conf(tls_port, port):
    return {
        "settings": {"listen_threads": 4},
        "listeners": {
            f"*:{tls_port}": {
                "pass": "routes",
                "tls": {"certificate": ['default'] * CERTIFICATES},
            },
            f"*:{port}": {"pass": "routes"},
        },
        "routes": [{"action": {"return": 200}}],
    }


def _open(port, wrap=None):
    sock = socket.create_connection(('127.0.0.1', port), 5)

    if wrap is not None:
        sock = wrap(sock)

    # A request without its end: the reconfiguration does not close it.
    sock.sendall(b'GET / HTTP/1.1\r\nHost: localhost\r\n')

    return sock


@pytest.mark.slow
def test_tls_conf_release_two_threads():
    """
    A configuration with a TLS listener and a plain listener is replaced, and
    then the last connections of both close at the same time in two router
    threads.  The thread that frees the TLS configuration must still hold the
    memory pool that the other thread destroys.
    """
    client.certificate()

    ports = [
        (port_map.port(8080), port_map.port(8081)),
        (port_map.port(8082), port_map.port(8083)),
    ]

    assert 'success' in client.conf(_conf(*ports[0]))

    router = pid_by_name('unit: router')
    wrap = client._default_context.wrap_socket

    for i in range(ITERATIONS):
        tls_port, port = ports[i % 2]
        socks = [_open(tls_port, wrap), _open(port)]

        assert 'success' in client.conf(_conf(*ports[(i + 1) % 2]))

        for sock in socks:
            sock.close()

        time.sleep(0.05)

        assert pid_by_name('unit: router') == router, f'iteration {i}'

    assert 'success' in client.conf({"listeners": {}, "routes": []})
