import re
import shutil
import socket
import ssl
import subprocess
import time
from pathlib import Path

import pytest
from conftest import run_process
from unit.applications.lang.wasm_component import ApplicationWasmComponent
from unit.log import Log
from unit.option import option
from unit.utils import waitforsocket
from unit import port as port_map

prerequisites = {
    'modules': {'wasm-wasi-component': 'any'},
    'features': {'cargo_component': True},
}

client = ApplicationWasmComponent()


def test_wasm_component():
    client.load('hello_world')

    req = client.get()

    assert client.get()['status'] == 200
    assert req['body'] == 'Hello'


def test_wasm_component_access_empty(findall):
    # "access" without "filesystem" gives no directories.
    client.load('hello_world', access={})

    resp = client.get()
    assert resp['status'] == 200, 'status'
    assert resp['body'] == 'Hello', 'body'

    assert findall(r'exited on signal') == [], 'no crash'


def test_wasm_component_cstring_nul():
    # "component" is consumed as a NUL-terminated C-string path; an embedded
    # NUL (survives JSON parsing) or an empty value must be rejected at
    # validation.  "spare": 0 exercises validation without spawning.
    def conf_component(value):
        return client.conf(
            {
                "app": {
                    "type": "wasm-wasi-component",
                    "processes": {"spare": 0},
                    "component": value,
                }
            },
            'applications',
        )

    resp = conf_component("/x\0y.wasm")
    assert 'null character' in resp.get('detail', ''), 'nul'

    resp = conf_component("")
    assert 'must not be empty' in resp.get('detail', ''), 'empty'


def test_wasm_component_execution_timeout_invalid():
    # "execution_timeout" is seconds and reaches the module as a 32-bit
    # millisecond value, so both ends are bounded at validation.
    def conf_timeout(value):
        return client.conf(
            {
                "app": {
                    "type": "wasm-wasi-component",
                    "processes": {"spare": 0},
                    "component": "/app.wasm",
                    "execution_timeout": value,
                }
            },
            'applications',
        )

    resp = conf_timeout(-1)
    assert 'must not be negative' in resp.get('detail', ''), 'negative'

    resp = conf_timeout(2147483 + 1)
    assert 'must not exceed' in resp.get('detail', ''), 'too large'

    assert 'success' in conf_timeout(2147483), 'largest'
    assert 'success' in conf_timeout(0), 'unbounded'


def test_wasm_component_obs_text():
    client.load('hello_world')

    # Non-UTF-8 / obs-text bytes in target must be lossily replaced with U+FFFD
    # rather than panicking/aborting the wasm worker.
    resp = client.http(
        b'GET /caf\xff\xfe HTTP/1.1\r\n'
        b'Host: localhost\r\n'
        b'Connection: close\r\n\r\n',
        raw=True,
    )
    assert resp['status'] == 200
    assert resp['body'] == 'Hello'

    # Non-UTF-8 / obs-text bytes in headers must also not crash the wasm worker.
    resp = client.http(
        b'GET / HTTP/1.1\r\n'
        b'Host: localhost\r\n'
        b'Custom: caf\xff\xfe\r\n'
        b'Connection: close\r\n\r\n',
        raw=True,
    )
    assert resp['status'] == 200
    assert resp['body'] == 'Hello'


def test_wasm_component_unrepresentable_request():
    client.load('hello_world')

    # Unit forwards bytes that the Rust "http" crate will not put in a URI:
    # obs-text in Host, and "<" or a control byte in the target.  Building the
    # request then fails, and that error must fail this request alone.  The
    # worker used to abort on it (SIGABRT), which conftest's Log.check_alerts()
    # would also catch on teardown.
    for req in (
        b'GET / HTTP/1.1\r\nHost: caf\xff\r\nConnection: close\r\n\r\n',
        b'GET /a<b HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
    ):
        assert client.http(req, raw=True)['status'] == 400, req

    # The worker is still alive and serving after both.
    assert client.get()['status'] == 200


def test_wasm_component_request_body():
    client.load('hello_world')

    # Exercises the request_read() loop.  A body larger than one read keeps
    # the loop going, and the component must still answer rather than spin or
    # read past the buffer.
    for size in (1, 8192, 128 * 1024):
        resp = client.post(body='x' * size)
        assert resp['status'] == 200, size
        assert resp['body'] == 'Hello', size


def test_wasm_component_execution_timeout():
    # "spin_loop" never yields and never answers.  A guest only yields at an
    # async wasi import, so without a deadline it stays inside a single
    # call_handle() poll forever, holding its store and a runtime thread.
    # "execution_timeout" arms the wasmtime epoch deadline that stops it.
    client.load('spin_loop', execution_timeout=1)

    assert client.get()['status'] == 500, 'preempted'

    # The worker survived the trap and serves the next request, which the
    # deadline stops the same way.  A trap is an ordinary Err out of
    # call_handle(), not a panic -- under `panic = 'abort'` a panic would
    # take the worker with it.
    #
    # Time this one, not the first: "spare" is 0, so the first request pays
    # for starting the process and compiling the component, which would let
    # a deadline that fired at 100 ms still clear the lower bound.
    start = time.time()
    assert client.get()['status'] == 500, 'worker alive'
    elapsed = time.time() - start

    # Not cut short of the configured timeout, and not far past it.  The
    # deadline is 1 s plus at most two 100 ms ticks; the rest of the margin
    # is the request itself.
    assert elapsed >= 1, elapsed
    assert elapsed < 5, elapsed

    # Assert the mechanism, not just the status: a guest that trapped for its
    # own reasons would answer 500 through the same path.  The epoch deadline
    # renders as an "interrupt" trap.
    assert Log.findall(r'wasm trap: interrupt') != [], 'stopped by the deadline'

    assert Log.findall(r'signal 6') == [], 'no abort'
    assert Log.findall(r'panicked at') == [], 'no panic'


def test_wasm_component_execution_timeout_body(skip_fds_check):
    # A request with a body still gets its full deadline.  The deadline is
    # armed inside the guest task rather than beside Store::new(), so the
    # body read no longer comes out of the guest's budget.
    #
    # This pins the property, not the regression: the smallest configurable
    # timeout is one second and the router hands the module a body that is
    # already complete, so reading a few megabytes costs milliseconds and
    # this passes under the old arming too.  Catching that directly would
    # need a body large enough to take about a second to read.
    skip_fds_check(router=True)

    client.load('spin_loop', execution_timeout=1)

    start = time.time()
    assert client.post(body='x' * (4 * 1024 * 1024))['status'] == 500, 'preempted'
    elapsed = time.time() - start

    # The guest still gets its full second after the body has been read.
    assert elapsed >= 1, elapsed

    assert Log.findall(r'signal 6') == [], 'no abort'



def _reap_spinning(app):
    """Kill a wasm worker that will not stop on its own.

    Without a deadline the guest never yields, so nothing in Unit can reclaim
    the worker: the router answers the client and unlinks the rpc data, but
    the process keeps running.  Reap it here so it does not outlive the test
    -- the same shape as test_app_start_timeout.py's _reap_stuck().
    """

    out = subprocess.run(
        ['ps', '-eo', 'pid,args'], capture_output=True, text=True, check=False
    ).stdout

    for line in out.splitlines():
        if f'unit: "{app}" application' in line:
            subprocess.run(
                ['kill', '-9', line.split()[0]], check=False
            )


def test_wasm_component_execution_timeout_absent(skip_alert, skip_fds_check):
    # The control for test_wasm_component_execution_timeout: the same guest
    # with no deadline is never stopped.  "limits": {"timeout"} bounds what
    # the CLIENT waits for -- the router answers 503 and unlinks the request
    # -- but it does not reach the application, so the worker spins on and
    # this test reaps it.
    #
    # That difference is the point: 503-from-the-router is not
    # 500-from-the-deadline, and "execution_timeout" is not a request timeout.
    skip_alert(r'exited on signal')
    skip_fds_check(router=True)

    try:
        client.load('spin_loop', limits={"timeout": 3})

        start = time.time()
        assert client.get(read_timeout=30)['status'] == 503, 'router gave up'
        elapsed = time.time() - start

        assert elapsed >= 3, elapsed

        assert Log.findall(r'wasm trap: interrupt') == [], 'no deadline fired'

    finally:
        _reap_spinning('spin_loop')


def test_wasm_component_execution_timeout_unreached():
    # A deadline a normal guest never approaches stays out of the way.  The
    # extra tick in the tick computation is there so a request is never cut
    # short of its timeout; this is the other half of that -- arming the
    # deadline must not cost a request that answers immediately.
    client.load('hello_world', execution_timeout=1)

    resp = client.get()

    assert resp['status'] == 200, 'answered'
    assert resp['body'] == 'Hello', 'body'

    # And again on a warm worker, where the store is armed per request.
    assert client.get()['status'] == 200, 'warm'


# Outbound HTTP through "access": {"outbound"}.  The "outbound_http" guest
# sends a GET to the URL in its "X-Target" request header and answers with
# the status and body it got, or with 502 and the name of the error code.
# The backend runs in a child process on 127.0.0.1 and answers with its name
# and the Host header it received.

BACKEND_PORT = port_map.port(7999)

# A port where nothing listens during these tests: one of the listener band
# that these tests do not configure.
OTHER_PORT = port_map.port(8084)


def run_backend(port, cert=None):
    context = None

    if cert is not None:
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(f'{cert}.crt', f'{cert}.key')

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(('127.0.0.1', port))
    sock.listen(5)

    while True:
        conn, _ = sock.accept()

        try:
            if context is not None:
                conn = context.wrap_socket(conn, server_side=True)

            data = b''
            while b'\r\n\r\n' not in data:
                part = conn.recv(4096)
                if not part:
                    break
                data += part

            host = b''
            for line in data.split(b'\r\n')[1:]:
                if line.lower().startswith(b'host:'):
                    host = line[5:].strip()

            body = b'backend ' + host
            conn.sendall(
                b'HTTP/1.1 200 OK\r\n'
                b'Content-Length: ' + str(len(body)).encode() + b'\r\n'
                b'Connection: close\r\n\r\n' + body
            )

        except (OSError, ssl.SSLError):
            pass

        finally:
            conn.close()


def start_backend(cert=None):
    run_process(run_backend, BACKEND_PORT, cert)
    waitforsocket(BACKEND_PORT)


def fetch(url):
    return client.get(
        headers={'Host': 'localhost', 'X-Target': url, 'Connection': 'close'}
    )


def refusals(origin):
    return Log.findall(
        rf'outbound HTTP request to {re.escape(origin)} refused by '
        r'"access": \{"outbound"\}: (.*)$'
    )


def test_wasm_component_outbound_absent():
    # Without "outbound" every request is refused, as before, and now the
    # refusal is in the log.
    start_backend()
    client.load('outbound_http')

    resp = fetch(f'http://127.0.0.1:{BACKEND_PORT}/')
    assert resp['status'] == 502, 'status'
    assert 'HttpRequestDenied' in resp['body'], 'error code'

    assert refusals(f'http://127.0.0.1:{BACKEND_PORT}') == [
        'no entry matches it'
    ], 'logged'


def test_wasm_component_outbound_ip():
    start_backend()
    client.load(
        'outbound_http',
        access={"outbound": [f"http://127.0.0.1:{BACKEND_PORT}"]},
    )

    resp = fetch(f'http://127.0.0.1:{BACKEND_PORT}/path?q=1')
    assert resp['status'] == 200, 'status'

    # The Host header is the authority of the request.
    assert resp['body'] == f'backend 127.0.0.1:{BACKEND_PORT}', 'body'


def test_wasm_component_outbound_localhost():
    # "localhost" is resolved by the host, and an exact "localhost" entry
    # may reach a loopback address.  If it resolves to ::1 first, nothing
    # listens there and the next address is tried.
    start_backend()
    client.load(
        'outbound_http',
        access={"outbound": [f"http://localhost:{BACKEND_PORT}"]},
    )

    resp = fetch(f'http://localhost:{BACKEND_PORT}/')
    assert resp['status'] == 200, 'status'
    assert resp['body'] == f'backend localhost:{BACKEND_PORT}', 'body'


def test_wasm_component_outbound_mismatch():
    # Another port, another scheme, another host, and a name for the
    # address: none of them covers http://127.0.0.1:<port>.
    start_backend()
    client.load(
        'outbound_http',
        access={
            "outbound": [
                f"http://127.0.0.1:{OTHER_PORT}",
                f"https://127.0.0.1:{BACKEND_PORT}",
                f"http://127.0.0.2:{BACKEND_PORT}",
                f"http://localhost:{BACKEND_PORT}",
            ]
        },
    )

    origin = f'http://127.0.0.1:{BACKEND_PORT}'

    for _ in range(3):
        resp = fetch(f'{origin}/')
        assert resp['status'] == 502, 'status'
        assert 'HttpRequestDenied' in resp['body'], 'error code'

    # One line per origin and process, however often the guest tries.
    assert refusals(origin) == ['no entry matches it'], 'logged once'

    # A target that the first entry allows, on a port where nothing listens.
    resp = fetch(f'http://127.0.0.1:{OTHER_PORT}/')
    assert resp['status'] == 502, 'status other port'
    assert 'ConnectionRefused' in resp['body'], 'allowed, nothing listens'


def test_wasm_component_outbound_star_loopback():
    # "*" covers every origin, but only public addresses.
    start_backend()
    client.load('outbound_http', access={"outbound": ["*"]})

    resp = fetch(f'http://127.0.0.1:{BACKEND_PORT}/')
    assert resp['status'] == 502, 'status'
    assert 'DestinationIpProhibited' in resp['body'], 'error code'
    assert 'backend' not in resp['body'], 'no data'

    assert refusals(f'http://127.0.0.1:{BACKEND_PORT}') == [
        'entry "*": 127.0.0.1 is a loopback address, '
        'and the entry allows only public addresses'
    ], 'logged with the reason'


def test_wasm_component_outbound_wildcard():
    # "*.localhost" covers the names below "localhost" and not the name
    # itself.  A matching name would be resolved, and resolving an
    # arbitrary name can leave this host, so the matching half is covered
    # by the unit tests of the module (cargo test, outbound::tests::wildcard).
    # This is the half that needs no resolver: the bare domain is refused
    # by the allow-list before any lookup.
    start_backend()
    client.load(
        'outbound_http',
        access={"outbound": [f"http://*.localhost:{BACKEND_PORT}"]},
    )

    resp = fetch(f'http://localhost:{BACKEND_PORT}/')
    assert resp['status'] == 502, 'status'
    assert 'HttpRequestDenied' in resp['body'], 'bare domain'

    assert refusals(f'http://localhost:{BACKEND_PORT}') == [
        'no entry matches it'
    ], 'logged'


def make_tls_files(temp_dir):
    """A CA and a certificate for "localhost" signed by it.

    The helper in unit/applications/tls.py marks every certificate as a CA,
    which the client in the module (webpki) refuses for a server, so the
    test makes its own pair here.
    """

    if shutil.which('openssl') is None:
        pytest.skip('requires the openssl command')

    conf = Path(f'{temp_dir}/outbound-openssl.conf')
    conf.write_text(
        """[ req ]
distinguished_name = dn
x509_extensions = ca_ext
prompt = no

[ dn ]
CN = outbound test CA

[ ca_ext ]
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign,cRLSign
subjectKeyIdentifier = hash
""",
        encoding='utf-8',
    )

    ext = Path(f'{temp_dir}/outbound-leaf.ext')
    ext.write_text(
        """basicConstraints = CA:FALSE
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = DNS:localhost
""",
        encoding='utf-8',
    )

    ca = f'{temp_dir}/outbound-ca'
    leaf = f'{temp_dir}/outbound-leaf'

    for cmd in (
        ['openssl', 'req', '-x509', '-new', '-newkey', 'rsa:2048',
         '-nodes', '-days', '1', '-config', str(conf),
         '-keyout', f'{ca}.key', '-out', f'{ca}.crt'],
        ['openssl', 'req', '-new', '-newkey', 'rsa:2048', '-nodes',
         '-config', str(conf), '-subj', '/CN=localhost/',
         '-keyout', f'{leaf}.key', '-out', f'{leaf}.csr'],
        ['openssl', 'x509', '-req', '-in', f'{leaf}.csr', '-CA',
         f'{ca}.crt', '-CAkey', f'{ca}.key', '-set_serial', '4096',
         '-days', '1', '-extfile', str(ext), '-out', f'{leaf}.crt'],
    ):
        subprocess.check_output(cmd, stderr=subprocess.STDOUT)

    return ca, leaf


def test_wasm_component_outbound_https(temp_dir):
    ca, leaf = make_tls_files(temp_dir)
    start_backend(cert=leaf)

    client.load(
        'outbound_http',
        access={"outbound": [f"https://localhost:{BACKEND_PORT}"]},
        environment={"SSL_CERT_FILE": f'{ca}.crt'},
    )

    resp = fetch(f'https://localhost:{BACKEND_PORT}/')
    assert resp['status'] == 200, 'status'
    assert resp['body'] == f'backend localhost:{BACKEND_PORT}', 'body'


def test_wasm_component_outbound_https_untrusted(temp_dir):
    # The same backend, and the trust store of the system, which does not
    # hold the test CA.
    _, leaf = make_tls_files(temp_dir)
    start_backend(cert=leaf)

    client.load(
        'outbound_http',
        access={"outbound": [f"https://localhost:{BACKEND_PORT}"]},
    )

    resp = fetch(f'https://localhost:{BACKEND_PORT}/')
    assert resp['status'] == 502, 'status'
    assert 'TlsCertificateError' in resp['body'], 'error code'
    assert 'backend' not in resp['body'], 'no data'


def test_wasm_component_outbound_invalid():
    def conf_outbound(value):
        return client.conf(
            {
                "app": {
                    "type": "wasm-wasi-component",
                    "processes": {"spare": 0},
                    "component": "/app.wasm",
                    "access": {"outbound": value},
                }
            },
            'applications',
        )

    for entry in (
        'example.org',
        'ftp://example.org',
        'HTTPS://example.org',
        'https://',
        'https://example.org/',
        'https://example.org/path',
        'https://example.org?q',
        'https://example.org#f',
        'https://user@example.org',
        'https://example.org:',
        'https://example.org:0',
        'https://example.org:65536',
        'https://example.org:1x',
        'https://example.org:443:443',
        'https://exa_mple.org',
        'https://-example.org',
        'https://example-.org',
        'https://example.org.',
        'https://example..org',
        'https://a.*.example.org',
        'https://*example.org',
        'https://*',
        'https://127.1',
        'https://256.0.0.1',
        'https://01.2.3.4',
        'https://example.123',
        'https://[::1',
        'https://[::1]x',
        'https://[example.org]',
        'https://::1',
        f'https://{"a" * 64}.example.org',
        'https://0x7f000001',
        'https://[::1:]',
        'https://[::ffff:01.2.3.4]',
    ):
        resp = conf_outbound([entry])
        assert 'is invalid' in resp.get('detail', ''), entry

    # The reason comes first, so a long entry cannot push it out.
    resp = conf_outbound(['http://' + 'a' * 5000])
    detail = resp.get('detail', '')
    assert 'must be 1 to 253 bytes long' in detail, 'reason of a long entry'
    assert len(detail) < 300, 'the entry is cut'

    resp = conf_outbound([1])
    assert 'only string values' in resp.get('detail', ''), 'type'

    resp = conf_outbound('https://example.org')
    assert 'error' in resp, 'not an array'

    resp = conf_outbound(['https://example.org\0'])
    assert 'null character' in resp.get('detail', ''), 'nul'

    assert 'success' in conf_outbound(
        [
            '*',
            'http://example.org',
            'https://Example.ORG:8443',
            'https://*.example.org',
            'http://127.0.0.1:8081',
            'http://[::1]:8081',
            'http://localhost',
        ]
    ), 'valid'

    assert 'success' in conf_outbound([]), 'empty'


# The same entries and verdicts as AGREEMENT and parsers_agree() in
# src/wasm-wasi-component/src/outbound.rs, which puts them through the
# parser of the module.  Both sides must give these verdicts: an entry that
# the controller accepts must never stop the module.
N253 = '.'.join(['a' * 63, 'b' * 63, 'c' * 63, 'd' * 61])

AGREEMENT = [
    ('*', True),
    ('http://example.org', True),
    ('https://Example.ORG:8443', True),
    ('https://*.example.org', True),
    ('http://127.0.0.1:8000', True),
    ('http://[::1]:8000', True),
    ('http://localhost', True),
    ('', False),
    ('h', False),
    ('http://', False),
    ('http://[', False),
    ('http://example.org:', False),
    ('http://[]', False),
    ('http://[:]', False),
    ('http://[::]', True),
    ('http://[:1:2:3:4:5:6:7:8]', False),
    ('http://[:1::]', False),
    ('http://[::1:]', False),
    ('http://[1::2:]', False),
    ('http://[::ffff:01.2.3.4]', False),
    ('http://[::ffff:0001.2.3.4]', False),
    ('http://[::ffff:1..2.3]', False),
    ('http://[1:2:3:4:5:6:7::]', True),
    ('http://[::2:3:4:5:6:7:8]', True),
    ('http://[::ffff:127.0.0.1]', True),
    ('http://[::1.2.3.4]', True),
    ('http://[1.2.3.4]', False),
    ('http://[fe80::1%25eth0]', False),
    ('http://[FE80::1]', True),
    ('http://[1:2:3:4:5:6:7:8]', True),
    ('http://[1:2:3:4:5:6:7:8:9]', False),
    ('http://[00001::]', False),
    ('http://[1::2::3]', False),
    ('http://[::ffff:256.1.1.1]', False),
    ('http://[::ffff:1.2.3]', False),
    ('http://[a]', False),
    ('http://[::1]]', False),
    ('http://[::1]x', False),
    ('http://[::1]:', False),
    ('http://[::1]:0', False),
    ('http://[::1]:65535', True),
    ('http://::1', False),
    ('http://example.org:00080', True),
    ('http://example.org:080', True),
    ('http://example.org:123456', False),
    ('http://example.org:99999999999999999999', False),
    ('http://example.org:+80', False),
    ('http://exa\x00mple.org', False),
    ('http://exémple.org', False),
    ('http://xn--exmple-cua.org', True),
    ('http://a', True),
    ('http://1a', True),
    ('http://a.1', False),
    ('http://0x7f.1', False),
    ('http://0x7f000001', False),
    ('http://0x7f.0x1', False),
    ('http://0X1', False),
    ('http://a.0x', False),
    ('http://0xg1', True),
    ('http://2130706433', False),
    ('http://127.1', False),
    ('http://1.2.3.04', False),
    ('http://0.0.0.0', True),
    ('http://255.255.255.255', True),
    ('http://1.2.3.4.5', False),
    ('http://.', False),
    ('http://*.localhost', True),
    ('http://*.', False),
    ('http://*', False),
    ('https://*.*.example.org', False),
    ('*.example.org', False),
    ('http://example.org/', False),
    ('http://user@example.org', False),
    ('http://exa_mple.org', False),
    ('http://-a.org', False),
    ('http://a-.org', False),
    ('http://example.org.', False),
    ('HTTP://example.org', False),
    (' http://example.org', False),
    ('http://example.org ', False),
    ('http://%s%n%V%%', False),
    ('http://[::ffff:0:7f00:1]', True),
    ('http://[fd00:ec2::254]', True),
    ('http://168.63.129.16', True),
    ('http://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.org', True),
    ('http://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.org', False),
    (f'http://{N253}', True),
    (f'http://{N253}d', False),
    (f'http://*.{N253}', True),
    ('http://' + 'a' * 5000, False),
]


def test_wasm_component_outbound_agree():
    def conf_outbound(value):
        return client.conf(
            {
                "app": {
                    "type": "wasm-wasi-component",
                    "processes": {"spare": 0},
                    "component": "/app.wasm",
                    "access": {"outbound": value},
                }
            },
            'applications',
        )

    for entry, valid in AGREEMENT:
        assert ('success' in conf_outbound([entry])) == valid, entry


def test_wasm_component_outbound_agree_start():
    # Every entry that the controller accepts, given to a real application:
    # the module must parse them all and answer.  Without "X-Target" the
    # guest answers 400 itself.
    client.load(
        'outbound_http',
        access={"outbound": [e for e, valid in AGREEMENT if valid]},
    )

    resp = client.get()
    assert resp['status'] == 400, 'the application started'
    assert resp['body'] == 'no X-Target header', 'the guest answered'


def run_silent_backend(port):
    # Listens and never accepts: a connection completes in the backlog or
    # waits, and no response ever comes.
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(('127.0.0.1', port))
    sock.listen(1)

    while True:
        time.sleep(1)


def test_wasm_component_outbound_flood(temp_dir):
    # One guest request starts 1500 outbound requests.  The worker has 64
    # slots, so 64 connect and time out after the guest's 2 s, and the rest
    # get connection-limit-reached at once.  Without the limit the 1500
    # sockets fill a descriptor table of 1024, and the next request of the
    # worker fails: with a "filesystem" directory it cannot open it and
    # answers 500.
    run_process(run_silent_backend, BACKEND_PORT)
    waitforsocket(BACKEND_PORT)

    client.load(
        'outbound_http',
        access={
            "outbound": [f"http://127.0.0.1:{BACKEND_PORT}"],
            "filesystem": [temp_dir],
        },
    )

    resp = client.get(
        headers={
            'Host': 'localhost',
            'X-Target': f'http://127.0.0.1:{BACKEND_PORT}/',
            'X-Count': '1500',
            'Connection': 'close',
        },
        read_timeout=60,
    )
    assert resp['status'] == 200, 'flood answered'

    counts = dict(
        line.split('=') for line in resp['body'].split('\n') if line
    )
    assert int(counts.get('ConnectionLimitReached', 0)) == 1500 - 64, counts
    assert sum(int(v) for v in counts.values()) == 1500, counts

    # The worker still has descriptors for its next request.
    resp = client.get()
    assert resp['status'] == 400, 'next request'
    assert resp['body'] == 'no X-Target header', 'next request body'
