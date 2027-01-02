import socket
import ssl

import pytest

from unit import port as port_map
from unit.applications.tls import ApplicationTLS
from unit.option import option

prerequisites = {'modules': {'openssl': 'any'}}

client = ApplicationTLS()

# A session ticket key: 16 bytes of name, an AES key and an HMAC key.
KEY = 'U1oDTh11mMxODuw12gS0EXX1E/PkZG13cJNQ6m5+6BGlfPTjNlIEw7PSVU3X1gTE'

VERSIONS = [ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3]


def configure(listeners):
    assert 'success' in client.conf(
        {
            "listeners": {
                f"*:{port}": {
                    "pass": "routes",
                    "tls": {"certificate": cert, "session": session},
                }
                for port, (cert, session) in listeners.items()
            },
            "routes": [{"action": {"return": 200}}],
            "applications": {},
        }
    ), 'configure listeners'


@pytest.fixture(autouse=True)
def setup_method_fixture():
    client.certificate()
    client.certificate('other')


@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_session_id_context(version):
    # The listeners share a ticket key, so each can decrypt the tickets of
    # the others.  8080 and 8082 serve the same certificate, 8081 another
    # one.  A resumed handshake has no certificate exchange: if 8081 resumed
    # a session of 8080, the client would go on believing it talks to
    # "default".

    session = {"tickets": KEY}

    configure(
        {
            port_map.port(8080): ('default', session),
            port_map.port(8081): ('other', session),
            port_map.port(8082): ('default', session),
        }
    )

    ctx = client.context(version)

    sess, reused = client.get_session(ctx)
    assert not reused, 'new'
    assert sess.has_ticket, 'ticket issued'

    _, reused = client.get_session(ctx, sess)
    assert reused, 'resumed by the listener that issued the ticket'

    _, reused = client.get_session(ctx, sess, port=8082)
    assert reused, 'resumed by a listener with the same certificate'

    _, reused = client.get_session(ctx, sess, port=8081)
    assert not reused, 'full handshake under another certificate'


@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_session_id_context_certificate_replaced(version):
    # The same listener and ticket key; the certificate is replaced under
    # its name, as a renewal does.

    configure({port_map.port(8080): ('default', {"tickets": KEY})})

    ctx = client.context(version)

    sess, _ = client.get_session(ctx)

    _, reused = client.get_session(ctx, sess)
    assert reused, 'resumed before the replacement'

    client.certificate('default', False)
    assert 'success' in client.certificate_load('default')

    _, reused = client.get_session(ctx, sess)
    assert not reused, 'full handshake after the replacement'


@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_session_id_context_sni_certificate_replaced(version):
    # The server name selects "other", which is not the default certificate
    # of the listener.  Only "other" is replaced.

    listeners = {
        port_map.port(8080): (['default', 'other'], {"tickets": KEY})
    }
    headers = {'Host': 'other'}

    configure(listeners)

    ctx = client.context(version)

    sess, reused = client.get_session(ctx, headers=headers)
    assert not reused, 'new'

    _, reused = client.get_session(ctx, sess, headers=headers)
    assert reused, 'resumed before the replacement'

    configure(listeners)

    _, reused = client.get_session(ctx, sess, headers=headers)
    assert reused, 'resumed after the same configuration is applied again'

    client.certificate('other', False)
    assert 'success' in client.certificate_load('other')

    _, reused = client.get_session(ctx, sess, headers=headers)
    assert not reused, 'full handshake after the replacement'


@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_session_id_context_chain(version):
    # The certificate stays, and the rest of its chain changes.  A listener
    # with the same two certificates in two bundles is another one too.

    def load_chain(chain):
        bundle = ''

        for file in ('default.key', 'default.crt', f'{chain}.crt'):
            with open(f'{option.temp_dir}/{file}', encoding='utf-8') as f:
                bundle += f.read()

        assert 'success' in client.conf(bundle, '/certificates/chained')

    client.certificate('third', False)
    load_chain('other')

    session = {"tickets": KEY}

    configure(
        {
            port_map.port(8080): ('chained', session),
            port_map.port(8081): (['default', 'other'], session),
        }
    )

    ctx = client.context(version)

    sess, reused = client.get_session(ctx)
    assert not reused, 'new'

    _, reused = client.get_session(ctx, sess, port=8081)
    assert not reused, 'full handshake with other bundles'

    _, reused = client.get_session(ctx, sess)
    assert reused, 'resumed before the replacement'

    load_chain('third')

    _, reused = client.get_session(ctx, sess)
    assert not reused, 'full handshake after the replacement'


@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_session_id_context_client_verification(version, skip_alert):
    # A session of a client without a certificate must not let it in after
    # the listener starts to ask for one.

    skip_alert(r'SSL_do_handshake.+failed')

    def answered(sess=None):
        try:
            with (
                socket.create_connection(
                    ('127.0.0.1', port_map.port(8080)), timeout=10
                ) as sock,
                ctx.wrap_socket(sock, session=sess) as tls,
            ):
                tls.sendall(b'GET / HTTP/1.1\r\nHost: a\r\n\r\n')
                return tls.recv(64).startswith(b'HTTP/1.1 200')

        except OSError:
            return False

    configure({port_map.port(8080): ('default', {"tickets": KEY})})

    ctx = client.context(version)

    sess, reused = client.get_session(ctx)
    assert not reused, 'new'
    assert answered(sess), 'resumed'

    assert 'success' in client.conf(
        {"VerifyMode": "Require"}, 'listeners/*:8080/tls/conf_commands'
    ), 'verify the clients'

    assert not answered(), 'new, without a certificate'
    assert not answered(sess), 'resumed, without a certificate'


def test_tls_session_id_context_cache():
    # The session cache checks the context too.  Tickets are off: a TLS 1.2
    # client resumes by session id, and a TLS 1.3 client gets a ticket that
    # only names a cache entry.

    configure({port_map.port(8080): ('default', {"cache_size": 16})})

    for version, tickets in zip(VERSIONS, (False, True)):
        ctx = client.context(version, tickets=tickets)

        sess, reused = client.get_session(ctx)
        assert not reused, f'{version.name} new'

        _, reused = client.get_session(ctx, sess)
        assert reused, f'{version.name} resumed from the cache'
