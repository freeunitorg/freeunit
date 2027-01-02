import base64
import ssl
import time

import pytest

from unit.applications.tls import ApplicationTLS
from unit.option import option
from unit import port as port_map

prerequisites = {'modules': {'openssl': 'any'}}

client = ApplicationTLS()

# Session ticket keys: 16 bytes of name, an AES key and an HMAC key.
KEY1 = 'U1oDTh11mMxODuw12gS0EXX1E/PkZG13cJNQ6m5+6BGlfPTjNlIEw7PSVU3X1gTE'
KEY2 = '5AV0DSYIYbZWZQB7fCnTHZmMxtotb/aXjam+n2XS79lTvX3Tq9xGqpC8XKNEF2lt'

VERSIONS = [ssl.TLSVersion.TLSv1_2, ssl.TLSVersion.TLSv1_3]

# The windows of a key by its age, to the millisecond, are checked with a
# test clock in src/test/nxt_openssl_server_init_test.c.  A test here either
# waits for at least some time or rotates the keys by a reconfiguration, so
# a slow machine cannot fail it.


def conf(listeners):
    return {
        "listeners": {
            f"*:{port}": {
                "pass": "routes",
                "tls": {"certificate": "default", "session": session},
            }
            for port, session in listeners.items()
        },
        "routes": [{"action": {"return": 200}}],
        "applications": {},
    }


def configure(listeners):
    assert 'success' in client.conf(conf(listeners)), 'configure listeners'


def rotation(tickets, lifetime):
    return {"tickets": tickets, "ticket_lifetime": lifetime}


def same_name(key):
    """The secrets of a key under the name of KEY1."""
    raw = base64.b64decode(KEY1)[:16] + base64.b64decode(key)[16:]
    return base64.b64encode(raw).decode()


@pytest.fixture(autouse=True)
def setup_method_fixture():
    client.certificate()


def test_tls_ticket_rotation():
    # A key is dropped two lifetimes after it was created: its tickets then
    # get a full handshake, not an alert.  "timeout" is at its default of
    # 300 seconds, so it is the key that ends the tickets here.

    configure({port_map.port(8080): rotation(True, 1)})

    sessions = []

    for version in VERSIONS:
        ctx = client.context(version)

        sess, reused = client.get_session(ctx)
        assert not reused, f'{version.name} new'
        assert sess.has_ticket, f'{version.name} ticket issued'

        sessions.append((version, ctx, sess))

    time.sleep(2.2)

    for version, ctx, sess in sessions:
        _, reused = client.get_session(ctx, sess)
        assert not reused, f'{version.name} full handshake, the key is gone'


@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_ticket_rotation_reconfigure(version):
    # A reconfiguration builds a new TLS context.  The keys belong to the
    # listener, so the tickets survive it; the key that OpenSSL generates
    # for "tickets": true without "ticket_lifetime" does not.

    configure({port_map.port(8080): rotation(True, 300)})

    ctx = client.context(version)

    sess, reused = client.get_session(ctx)
    assert not reused, 'new'

    assert 'success' in client.conf('[{"action": {"return": 200}}]', 'routes')

    _, reused = client.get_session(ctx, sess)
    assert reused, 'resumed after a reconfiguration'

    assert 'success' in client.conf(
        '600', 'listeners/*:8080/tls/session/ticket_lifetime'
    )

    _, reused = client.get_session(ctx, sess)
    assert reused, 'resumed after a change of the lifetime'


def test_tls_ticket_rotation_returns():
    # A configuration without "ticket_lifetime" drops the keys, also if an
    # open connection still holds the old configuration.

    rotating = {port_map.port(8080): rotation(True, 300)}

    configure(rotating)

    ctx = client.context(ssl.TLSVersion.TLSv1_3)
    sess, _ = client.get_session(ctx)

    _, sock = client.get(
        headers={'Host': 'localhost', 'Connection': 'keep-alive'},
        start=True,
        read_timeout=1,
        wrapper=ctx.wrap_socket,
    )

    configure({port_map.port(8080): {"tickets": True}})
    configure(rotating)

    _, reused = client.get_session(ctx, sess)
    assert not reused, 'the old ticket does not come back'

    sock.close()


@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_ticket_rotation_configured_keys(version):
    # A key from the configuration is replaced.  8080 rotates; 8081 and 8082
    # have one static key each and tell which key encrypted a ticket.

    configure(
        {
            port_map.port(8080): rotation(KEY1, 300),
            port_map.port(8081): {"tickets": KEY1},
            port_map.port(8082): {"tickets": KEY2},
        }
    )

    ctx = client.context(version)

    old, reused = client.get_session(ctx)
    assert not reused, 'new'

    _, reused = client.get_session(ctx, old, port=8081)
    assert reused, 'ticket of the configured key'

    assert 'success' in client.conf(
        f'"{KEY2}"', 'listeners/*:8080/tls/session/tickets'
    ), 'replace the key'

    new, reused = client.get_session(ctx)
    assert not reused, 'new after the replacement'

    _, reused = client.get_session(ctx, new, port=8082)
    assert reused, 'the new key issues'

    _, reused = client.get_session(ctx, old)
    assert reused, 'the key that left the configuration still decrypts'



@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_ticket_rotation_issuing_key(version):
    # The last element of "tickets" issues, also when the ring of the
    # listener has that key already: after a reorder, and after the key at
    # the front leaves the list.  8081 and 8082 tell which key encrypted a
    # ticket.

    def issued_by(port):
        ctx = client.context(version)
        sess, _ = client.get_session(ctx)
        _, reused = client.get_session(ctx, sess, port=port)
        return reused

    configure(
        {
            port_map.port(8080): rotation([KEY1, KEY2], 300),
            port_map.port(8081): {"tickets": KEY1},
            port_map.port(8082): {"tickets": KEY2},
        }
    )

    assert issued_by(port=8082), 'the last key issues'

    assert 'success' in client.conf(
        f'["{KEY2}", "{KEY1}"]', 'listeners/*:8080/tls/session/tickets'
    ), 'reorder'

    assert issued_by(port=8081), 'the last key issues after a reorder'

    assert 'success' in client.conf(
        f'"{KEY2}"', 'listeners/*:8080/tls/session/tickets'
    ), 'drop the issuing key'

    assert issued_by(port=8082), 'the remaining key issues'


@pytest.mark.parametrize('version', VERSIONS, ids=lambda v: v.name)
def test_tls_ticket_rotation_same_name(version):
    # A new key is listed under the name of the old one, its first 16 bytes.
    # The new secrets are in effect, not those of the old key.

    new_key = same_name(KEY2)

    configure(
        {
            port_map.port(8080): rotation(KEY1, 300),
            port_map.port(8081): {"tickets": new_key},
        }
    )

    ctx = client.context(version)

    old, reused = client.get_session(ctx)
    assert not reused, 'new'

    assert 'success' in client.conf(
        f'"{new_key}"', 'listeners/*:8080/tls/session/tickets'
    ), 'replace the key'

    _, reused = client.get_session(ctx, old)
    assert not reused, 'the ticket of the old secrets gets a full handshake'

    new, _ = client.get_session(ctx)

    _, reused = client.get_session(ctx, new, port=8081)
    assert reused, 'the new secrets issue'


def test_tls_ticket_rotation_same_name_back():
    # The old key comes back in place of the new key of the same name.  The
    # new key is dropped then: its tickets do not work again once the old
    # key is two lifetimes old.

    ctx = client.context(ssl.TLSVersion.TLSv1_3)

    configure({port_map.port(8080): rotation(KEY1, 2)})
    client.get_session(ctx)

    time.sleep(1)

    configure({port_map.port(8080): rotation(same_name(KEY2), 2)})
    sess, _ = client.get_session(ctx)

    configure({port_map.port(8080): rotation(KEY1, 2)})

    _, reused = client.get_session(ctx, sess)
    assert not reused, 'the old key is back'

    time.sleep(3.2)

    _, reused = client.get_session(ctx, sess)
    assert not reused, 'the new key stays dropped'


def test_tls_ticket_rotation_configured_key_stale(wait_for_record):
    # A configured key that nobody replaces stops issuing after one lifetime
    # like any other key.  A generated key takes over, with a warning.

    configure(
        {
            port_map.port(8080): rotation(KEY1, 1),
            port_map.port(8081): {"tickets": KEY1},
        }
    )

    time.sleep(1.2)

    ctx = client.context(ssl.TLSVersion.TLSv1_3)

    sess, _ = client.get_session(ctx)

    # Keep the generated key for the checks below.
    assert 'success' in client.conf(
        '300', 'listeners/*:8080/tls/session/ticket_lifetime'
    )

    _, reused = client.get_session(ctx, sess, port=8081)
    assert not reused, 'not a ticket of the configured key'

    _, reused = client.get_session(ctx, sess)
    assert reused, 'a ticket of the generated key'

    assert (
        wait_for_record(r'\[warn\].+key is too old to issue tickets')
        is not None
    ), 'the stale key is logged'


def test_tls_ticket_rotation_expired_key_still_listed(wait_for_record):
    # The listed key has expired, and two configurations that still list it
    # come before the next handshake.  The warning is not lost.

    configure({port_map.port(8080): rotation(KEY1, 1)})

    ctx = client.context(ssl.TLSVersion.TLSv1_3)

    _, reused = client.get_session(ctx)
    assert not reused, 'new'

    time.sleep(2.2)

    for status in (201, 202):
        assert 'success' in client.conf(
            [{"action": {"return": status}}], 'routes'
        ), 'another configuration'

    assert 'success' in client.conf(
        [{"action": {"return": 200}}], 'routes'
    ), 'the last configuration'

    client.get_session(ctx)

    assert wait_for_record(r'too old to issue tickets') is not None


def test_tls_ticket_rotation_retired_key_first(wait_for_record):
    # The newer of two keys leaves the configuration, and the listed one is
    # too old to issue.  A generated key takes over, with the warning.

    configure({port_map.port(8080): rotation(KEY1, 3)})

    ctx = client.context(ssl.TLSVersion.TLSv1_3)
    client.get_session(ctx)

    time.sleep(2)

    configure({port_map.port(8080): rotation([KEY1, KEY2], 3)})
    client.get_session(ctx)

    time.sleep(1.2)

    configure({port_map.port(8080): rotation(KEY1, 3)})
    client.get_session(ctx)

    assert wait_for_record(r'too old to issue tickets') is not None


@pytest.mark.parametrize('age', [0, 1])
def test_tls_ticket_rotation_retired_key_dropped(age, wait_for_record):
    # As above, but both keys are dropped before the next handshake.  With
    # the age 1 the new configuration comes when KEY1 is dropped already.

    configure({port_map.port(8080): rotation(KEY1, 1)})

    ctx = client.context(ssl.TLSVersion.TLSv1_3)
    client.get_session(ctx)

    time.sleep(age)

    configure({port_map.port(8080): rotation([KEY1, KEY2], 1)})
    client.get_session(ctx)

    # KEY1 is too old to take the place of KEY2.
    time.sleep(1.2)

    configure({port_map.port(8080): rotation(KEY1, 1)})

    time.sleep(1.2)

    client.get_session(ctx)

    assert wait_for_record(r'too old to issue tickets') is not None


def test_tls_ticket_rotation_configured_to_generated(findall):
    # The configured key has expired when the configuration changes to
    # generated keys.  That is no reason for a warning.

    configure({port_map.port(8080): rotation(KEY1, 1)})

    ctx = client.context(ssl.TLSVersion.TLSv1_3)

    _, reused = client.get_session(ctx)
    assert not reused, 'new'

    time.sleep(2.2)

    assert 'success' in client.conf(
        'true', 'listeners/*:8080/tls/session/tickets'
    ), 'generated keys'

    _, reused = client.get_session(ctx)
    assert not reused, 'new under a generated key'

    assert findall(r'too old to issue tickets') == [], 'no warning'


def test_tls_ticket_rotation_generated_to_configured(findall, wait_for_record):
    # KEY1 is listed again when it is too old to issue.  The generated key
    # goes on, with one warning.

    configure({port_map.port(8080): rotation(KEY1, 2)})

    ctx = client.context(ssl.TLSVersion.TLSv1_3)
    client.get_session(ctx)

    configure({port_map.port(8080): rotation(True, 2)})

    time.sleep(2.2)

    client.get_session(ctx)

    configure({port_map.port(8080): rotation(KEY1, 2)})
    client.get_session(ctx)
    client.get_session(ctx)

    pattern = r'too old to issue tickets'
    assert wait_for_record(pattern) is not None
    assert len(findall(pattern)) == 1, 'one warning'


def test_tls_ticket_rotation_expired_configured_key():
    # A configured key that expired is not taken back by a reconfiguration
    # that still lists it: its old tickets would work again.

    configure(
        {
            port_map.port(8080): rotation(KEY1, 1),
            port_map.port(8081): {"tickets": KEY1},
        }
    )

    ctx = client.context(ssl.TLSVersion.TLSv1_3)

    old, _ = client.get_session(ctx)

    time.sleep(2.2)

    assert 'success' in client.conf('[{"action": {"return": 200}}]', 'routes')

    _, reused = client.get_session(ctx, old)
    assert not reused, 'a ticket of the expired key after a reconfiguration'

    # A longer lifetime does not bring the key back either.
    assert 'success' in client.conf(
        '300', 'listeners/*:8080/tls/session/ticket_lifetime'
    )

    _, reused = client.get_session(ctx, old)
    assert not reused, 'a ticket of the expired key after a longer lifetime'

    new, _ = client.get_session(ctx)

    _, reused = client.get_session(ctx, new, port=8081)
    assert not reused, 'the expired key does not issue'


def test_tls_ticket_rotation_rejected_configuration(skip_alert):
    # The router rejects a configuration after it has set up the TLS
    # listeners: here the access log cannot be opened.  The key of that
    # configuration must not reach the keys of the running one.

    skip_alert(r'failed to apply new conf')

    configure(
        {
            port_map.port(8080): rotation(KEY1, 300),
            port_map.port(8081): {"tickets": KEY2},
        }
    )

    ctx = client.context(ssl.TLSVersion.TLSv1_3)

    old, _ = client.get_session(ctx)

    rejected = conf(
        {
            port_map.port(8080): rotation(KEY2, 1),
            port_map.port(8081): {"tickets": KEY2},
        }
    )
    rejected["access_log"] = f'{option.temp_dir}/blah/access.log'

    assert 'error' in client.conf(rejected), 'the configuration is rejected'

    new, reused = client.get_session(ctx)
    assert not reused, 'new'

    _, reused = client.get_session(ctx, new, port=8081)
    assert not reused, 'the key of the rejected configuration does not issue'

    _, reused = client.get_session(ctx, old)
    assert reused, 'a ticket of the running configuration still resumes'


def test_tls_ticket_rotation_many_keys():
    # A ring has room for 16 keys.  A key that the configuration lists stays
    # when more keys than that come and go beside it.

    version = ssl.TLSVersion.TLSv1_3

    configure({port_map.port(8080): rotation(KEY1, 300)})

    ctx = client.context(version)

    sess, reused = client.get_session(ctx)
    assert not reused, 'new'

    for i in range(17):
        key = base64.b64encode(bytes([i + 1]) * 48).decode()

        assert 'success' in client.conf(
            [KEY1, key], 'listeners/*:8080/tls/session/tickets'
        ), 'another key'

        # A handshake puts the configuration to use.

        _, reused = client.get_session(ctx)
        assert not reused, 'new under another key'

    _, reused = client.get_session(ctx, sess)
    assert reused, 'the listed key still decrypts'


def test_tls_ticket_rotation_invalid():
    configure({port_map.port(8080): {"tickets": True}})

    def check(session):
        assert 'error' in client.conf(
            session, 'listeners/*:8080/tls/session'
        ), session

    check(rotation(True, 0))
    check(rotation(True, -1))
    check(rotation(True, 1.5))
    check(rotation(True, "60"))
    check(rotation(True, 2**31))

    # Nothing to rotate.
    check({"ticket_lifetime": 60})
    check(rotation(False, 60))
    check(rotation([], 60))

    # More keys than a rotating listener keeps a record of.
    check(rotation([KEY1] * 9, 60))

    # A ticket names its key by the first 16 bytes: which key would it be?
    check(rotation([KEY1, KEY2, same_name(KEY2)], 60))
    check(rotation([KEY1, KEY1], 60))

    assert 'success' in client.conf(
        {"tickets": [KEY1, same_name(KEY2)]}, 'listeners/*:8080/tls/session'
    ), 'without rotation such a list works as before'

    assert 'success' in client.conf(
        rotation([KEY1, KEY2], 60), 'listeners/*:8080/tls/session'
    )
