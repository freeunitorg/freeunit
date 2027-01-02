import socket
import ssl
import time

import pytest

from unit.applications.tls import ApplicationTLS
from unit.option import option
from unit.status import Status
from unit import port as port_map

prerequisites = {'modules': {'openssl': 'any'}}

client = ApplicationTLS()


@pytest.fixture(autouse=True)
def setup_method_fixture():
    if 'HAS_TLSv1_2' not in dir(ssl) or not ssl.HAS_TLSv1_2:
        pytest.skip('OpenSSL too old')

    client.certificate()

    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {
                    "pass": "routes",
                    "tls": {"certificate": "default"},
                }
            },
            "routes": [{"action": {"return": 200}}],
            "applications": {},
        }
    ), 'load application configuration'


def create_socket():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE

    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ssl_sock = ctx.wrap_socket(
        s, server_hostname='localhost', do_handshake_on_connect=False
    )
    ssl_sock.connect(('127.0.0.1', port_map.port(8080)))

    return ssl_sock


def wait_for_connections(name, count, timeout=50):
    # Linux gives a connection with no data to accept(2) only after
    # TCP_DEFER_ACCEPT (nxt_socket_defer_accept()), about 1 second.
    for _ in range(timeout):
        if Status.get(f'/connections/{name}') == count:
            return

        time.sleep(0.1)

    pytest.fail(f'{name} connections: {Status.get("/connections")}')


def clear_conf():
    assert 'success' in client.conf({"listeners": {}, "applications": {}})


@pytest.mark.skip('not yet')
def test_reconfigure_tls_switch():
    assert 'success' in client.conf_delete('listeners/*:8080/tls')

    (_, sock) = client.get(
        headers={'Host': 'localhost', 'Connection': 'keep-alive'},
        start=True,
        read_timeout=1,
    )

    assert 'success' in client.conf(
        {"pass": "routes", "tls": {"certificate": "default"}},
        'listeners/*:8080',
    )

    assert client.get(sock=sock)['status'] == 200, 'reconfigure'
    assert client.get_ssl()['status'] == 200, 'reconfigure tls'


def test_reconfigure_tls():
    if option.configure_flag['asan']:
        pytest.skip('not yet, router crash')

    ssl_sock = create_socket()

    ssl_sock.sendall("""GET / HTTP/1.1\r\n""".encode())

    # Let the router read the request line: a connection with nothing read is
    # idle, and a reconfiguration closes it.  With OpenSSL 4.1 the server sends
    # no session ticket here, so Nagle's algorithm in the client holds the line
    # until the delayed ACK of the handshake.
    time.sleep(0.5)

    clear_conf()

    ssl_sock.sendall(
        """Host: localhost\r\nConnection: close\r\n\r\n""".encode()
    )

    assert (
        client.recvall(ssl_sock).decode().startswith('HTTP/1.1 200 OK')
    ), 'finish request'


def test_reconfigure_tls_2():
    Status.init()

    ssl_sock = create_socket()

    wait_for_connections('accepted', 1)

    clear_conf()

    success = False

    try:
        ssl_sock.do_handshake()
    except ssl.SSLError:
        ssl_sock.close()
        success = True

    if not success:
        pytest.fail('Connection is not closed.')


def test_reconfigure_tls_removed_idle():
    # A connection to a TLS listener that has sent nothing yet waits for its
    # first bytes.  The reconfiguration keeps the listener and removes "tls"
    # from it, and then the ClientHello arrives.  The router read the TLS
    # configuration of the listener again, found none and called through a
    # null pointer: the router process exited on SIGSEGV, which the fixture
    # reports as a changed router pid.
    Status.init()

    ssl_sock = create_socket()

    wait_for_connections('accepted', 1)

    assert 'success' in client.conf({"pass": "routes"}, 'listeners/*:8080')

    # The router closes the connection: an EOF or a reset for the client.
    with pytest.raises(OSError):
        ssl_sock.do_handshake()

    ssl_sock.close()

    assert client.get()['status'] == 200, 'plain listener'


def test_reconfigure_tls_3():
    if option.configure_flag['asan']:
        pytest.skip('not yet, router crash')

    ssl_sock = create_socket()
    ssl_sock.do_handshake()

    clear_conf()

    assert client.get(sock=ssl_sock)['status'] == 408, 'request timeout'


@pytest.mark.parametrize('close', ['client', 'idle_timeout'])
def test_reconfigure_tls_keepalive_close(close):
    # A keep-alive TLS connection that is closed after a reconfiguration.
    #
    # The listener stays, so the reconfiguration replaces its joint at once
    # and releases the old one.  Only the request held the old router
    # configuration, and that reference went with the request.  The idle
    # connection's TLS state still points at the listener's nxt_tls_conf_t
    # in that configuration, and the TLS shutdown at close read it: a
    # heap-use-after-free under ASan, which the fixture's log check reports.
    if close == 'idle_timeout':
        assert 'success' in client.conf(
            {'http': {'idle_timeout': 1}}, 'settings'
        )

    Status.init()

    (resp, sock) = client.get_ssl(
        headers={'Host': 'localhost', 'Connection': 'keep-alive'},
        start=True,
        framed=True,
    )

    assert resp['status'] == 200, 'keep-alive request'

    assert 'success' in client.conf({'return': 201}, 'routes/0/action')

    if close == 'client':
        sock.close()

    else:
        # The router closes the idle connection itself.  It may write a
        # 408 response first (nxt_h1p_idle_response()), so read up to EOF.
        sock.settimeout(5)

        try:
            while sock.recv(4096) != b'':
                pass
        except TimeoutError:
            pytest.fail('the router did not close the idle connection')
        except OSError:
            # An SSL error or a reset: the router closed it.
            pass

    # The router counts the close after the TLS shutdown of the connection.
    # It must still be alive and serve the new configuration.
    wait_for_connections('closed', 1)

    assert client.get_ssl()['status'] == 201, 'router alive'
