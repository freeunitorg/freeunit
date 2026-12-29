import json
import os
import re
import socket
import subprocess
import time

import pytest

from conftest import run_process
from unit.option import option
from unit.applications.proto import ApplicationProto
from unit import port as port_map
from unit.utils import waitforsocket

client = ApplicationProto()

# fake_otlp — Rust mock OTLP collector (test/fake_otlp/) speaking both OTLP/HTTP
# and OTLP/gRPC, so the transport under test is chosen by config (--protocol),
# never by how the mock was built. CI installs it via the "Build fake_otlp" step
# in ci.yml, mirroring fake_upstream. Skip gracefully when it is not built.
# Overridable so the suite can be run against a locally built fake_otlp
# without root (installing into /usr/local/bin needs it).
FAKE_OTLP_BIN = os.environ.get('FAKE_OTLP_BIN', '/usr/local/bin/fake_otlp')

_skipif_no_fake_otlp = pytest.mark.skipif(
    not os.path.exists(FAKE_OTLP_BIN),
    reason=f'{FAKE_OTLP_BIN} not installed (build via test/fake_otlp)',
)

# The batch span processor flushes on its scheduled delay; give exports a
# generous window before declaring a span lost.
EXPORT_TIMEOUT = 20

# Window for the negative sampling test: long enough to exceed the flush
# interval, short enough to keep the suite snappy when nothing should arrive.
SAMPLING_CHECK_TIMEOUT = 10

# The gap between two writes of one request header, and the span duration
# that proves the span started at the first write and not at the second.
# The server may read the first write a little after the client sent it, so
# the bound is below the gap.
HEADER_GAP = 0.5
HEADER_GAP_MIN_NS = 400_000_000

# A 16-byte trace id / 8-byte span id used for the inheritance test.
TRACE_ID = '0af7651916cd43dd8448eb211c80319c'
PARENT_ID = 'b7ad6b7169203331'


def _get_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def _run_fake_otlp(
    port, requests=None, dump=None, protocol='http', status=None
):
    cmd = [FAKE_OTLP_BIN, '--port', str(port), '--protocol', protocol]
    if status is not None:
        cmd += ['--status', str(status)]
    if requests is not None:
        cmd += ['--requests', str(requests)]
    if dump is not None:
        cmd += ['--dump', dump]

    proc = subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    waitforsocket(port)
    return proc


def _kill(proc):
    if proc.poll() is None:
        proc.terminate()
    proc.wait()


def _config(telemetry):
    """A return-200 config skeleton wrapping the given telemetry block."""
    return {
        "settings": {"telemetry": telemetry},
        "listeners": {"*:8080": {"pass": "routes"}},
        "routes": [{"action": {"return": 200}}],
        "applications": {},
    }


def _valid_telemetry(
    collector_port, sampling_ratio=1.0, batch_size=1, protocol='http'
):
    # The OTLP SDK posts to the configured endpoint as-is (it does not append
    # the signal path), so an OTLP/HTTP endpoint must spell out /v1/traces to
    # reach a real collector — fake_otlp's hardened HTTP path rejects anything
    # else. OTLP/gRPC targets the host:port; the RPC method carries the path.
    if protocol == 'grpc':
        endpoint = f"http://127.0.0.1:{collector_port}"
    else:
        endpoint = f"http://127.0.0.1:{collector_port}/v1/traces"
    return {
        "endpoint": endpoint,
        "protocol": protocol,
        "sampling_ratio": sampling_ratio,
        "batch_size": batch_size,
    }


def _configure_or_skip(collector_port, sampling_ratio=1.0, protocol='http'):
    """Apply a valid OTel + return-200 config.

    A rejection here is disambiguated: if the error names the "telemetry"
    object, unit was built without --otel -> skip. Any *other* rejection of a
    known-good config is a real regression and is surfaced (fail), never masked
    by a skip. This is what lets the negative validation tests trust that a
    rejection came from the field validator under test.
    """
    conf = client.conf(
        _config(_valid_telemetry(collector_port, sampling_ratio, protocol=protocol))
    )
    if 'success' in conf:
        return
    if 'telemetry' in str(conf).lower():
        pytest.skip('unit built without --otel')
    pytest.fail(f'valid telemetry config rejected: {conf}')


def _require_otel():
    """Skip the test unless unit was built with --otel (known-good probe)."""
    _configure_or_skip(1)


STATUS_CODE_KEY = b'http.response.status_code'


def _otlp_int_value(value):
    """Encode an OTLP AnyValue int_value as it appears on the wire.

    int_value is field 3 of AnyValue with varint wire type, so the tag byte is
    (3 << 3) | 0 == 0x18, followed by the value as a base-128 varint.
    """
    out = bytearray(b'\x18')
    while True:
        byte = value & 0x7F
        value >>= 7
        out.append(byte | 0x80 if value else byte)
        if not value:
            return bytes(out)


def _has_keyed_int_attr(body, key, value):
    """Whether `key` is followed by an int_value attribute equal to `value`.

    The dump holds raw trace ids, span ids and timestamps, so the encoded value
    can occur anywhere by coincidence. Anchoring the search to the bytes just
    after each occurrence of the key is what makes this a statement about the
    attribute rather than about the payload.
    """
    want = _otlp_int_value(value)
    at = body.find(key)
    while at != -1:
        if want in body[at + len(key):at + len(key) + 16]:
            return True
        at = body.find(key, at + 1)
    return False


def _otlp_str_value(value):
    """Encode an OTLP AnyValue string_value as it appears on the wire.

    string_value is field 1 of AnyValue with length-delimited wire type, so the
    tag byte is (1 << 3) | 2 == 0x0a, followed by the length as a varint and the
    bytes themselves.
    """
    out = bytearray(b'\x0a')
    length = len(value)
    while True:
        byte = length & 0x7F
        length >>= 7
        out.append(byte | 0x80 if length else byte)
        if not length:
            break
    out += value
    return bytes(out)


def _has_keyed_str_attr(body, key, value):
    """Whether `key` is followed by a string_value attribute equal to `value`.

    Same anchoring rule as _has_keyed_int_attr: the payload holds raw trace ids
    and timestamps, so only the bytes just after an occurrence of the key make
    this a statement about the attribute.
    """
    want = _otlp_str_value(value)
    at = body.find(key)
    while at != -1:
        if want in body[at + len(key):at + len(key) + 16]:
            return True
        at = body.find(key, at + 1)
    return False


def _span_times(body, trace_id):
    """Return (start_unix_nano, end_unix_nano) of the first span in the dump
    whose trace id is `trace_id`.

    A Span message starts with its trace_id (field 1, 16 bytes), and the
    encoder writes the fields in field order, so the message is walked from
    that point: start_time_unix_nano is field 7 and end_time_unix_nano is
    field 8, both fixed64.
    """

    def varint(pos):
        value = shift = 0
        while True:
            byte = body[pos]
            pos += 1
            value |= (byte & 0x7F) << shift
            shift += 7
            if not byte & 0x80:
                return value, pos

    pos = body.find(b'\x0a\x10' + trace_id)
    assert pos != -1, 'no span with the trace id in the dump'
    start = end = None
    while pos < len(body):
        tag, pos = varint(pos)
        field, wire = tag >> 3, tag & 7
        if wire == 0:
            value, pos = varint(pos)
        elif wire == 1:
            value = int.from_bytes(body[pos:pos + 8], 'little')
            pos += 8
        elif wire == 2:
            length, pos = varint(pos)
            value = body[pos:pos + length]
            pos += length
        elif wire == 5:
            value = int.from_bytes(body[pos:pos + 4], 'little')
            pos += 4
        else:
            raise AssertionError(f'bad wire type {wire} in the span')
        if field == 7:
            start = value
        elif field == 8:
            end = value
            break
        elif field > 8:
            break
    assert start is not None and end is not None, 'span without times'
    return start, end


def _wait_for_trace(dump, want):
    """Poll the dump until a span with the raw trace id `want` is in it."""
    deadline = time.monotonic() + EXPORT_TIMEOUT
    body = b''
    while time.monotonic() < deadline:
        if os.path.exists(dump):
            with open(dump, 'rb') as f:
                body = f.read()
            if want in body:
                break
        time.sleep(0.2)
    return body


def _response_headers_lower(resp):
    return {k.lower(): v for k, v in resp['headers'].items()}


def _get_until_header(header, retries=150, delay=0.1, **kwargs):
    """Re-issue GET until `header` is present in the response, or retries run out.

    OTel (re)initialises asynchronously in the router *after* the control API
    has already accepted the telemetry config, so the very first request can
    race ahead of the tracer being ready: no span is created, hence no
    traceparent is injected. Poll to absorb that init lag -- the gRPC exporter
    in particular can take several seconds to establish on a loaded CI runner,
    which the previous 5s budget occasionally missed. The loop returns the
    moment the header appears, so a larger cap costs nothing on the happy path;
    a header that never appears still fails the caller's assertion, so a real
    regression is not masked. Extra kwargs are forwarded to `client.get`.
    """
    resp = client.get(**kwargs)
    for _ in range(retries):
        if resp['status'] == 200 and header in _response_headers_lower(resp):
            return resp
        time.sleep(delay)
        resp = client.get(**kwargs)
    return resp


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_span_exported_with_service_name(tmp_path, protocol):
    """A traced request exports a span carrying service.name=FreeUnit."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, requests=1, dump=dump, protocol=protocol)
    try:
        _configure_or_skip(port, protocol=protocol)

        # OTel init in the router is async; poll until the tracer is ready
        # (traceparent present) so the captured span is fully attributed and
        # the first request doesn't race ahead of tracer setup.
        assert _get_until_header('traceparent')['status'] == 200

        try:
            proc.wait(timeout=EXPORT_TIMEOUT)
        except subprocess.TimeoutExpired:
            pytest.fail('fake_otlp did not receive an exported span')

        with open(dump, 'rb') as f:
            body = f.read()
        assert b'FreeUnit' in body, 'exported span must carry service.name=FreeUnit'
        # Semconv span attributes: recorded via nxt_otel_rs_add_attrs, not as
        # the old free-form span events. The attribute *keys* still travel as
        # literal strings in the OTLP protobuf payload -- keying them by id
        # across the FFI changed where they live in the process, not the wire
        # format.
        assert b'http.request.method' in body, 'span must carry semconv method attr'
        assert b'url.path' in body, 'span must carry semconv url.path attr'
        assert b'http.response.status_code' in body, 'span must carry status attr'

        # url.scheme and network.protocol.version are constant per request, and
        # now travel as ids into a Rust-side table (nxt_otel_value_id_t).  Assert
        # the value beside its key, not the key alone: a mis-keyed id keeps the
        # key and changes the text.
        assert _has_keyed_str_attr(
            body, b'url.scheme', b'http'
        ), 'span must carry url.scheme=http'
        assert _has_keyed_str_attr(
            body, b'network.protocol.version', b'1.1'
        ), 'span must carry network.protocol.version=1.1'
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_span_application_type(tmp_path, protocol):
    """A request that reaches an application records unit.application.type.

    The value travels as a nxt_otel_value_id_t into ATTR_VALUE_STRINGS on the
    Rust side.  The return-200 route of the other tests never sets it.
    """
    if not option.available['modules'].get('python'):
        pytest.skip('no python module')

    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, requests=1, dump=dump, protocol=protocol)
    try:
        # Skips when unit was built without --otel.
        _configure_or_skip(port, protocol=protocol)

        app = f'{option.test_dir}/python/empty'
        conf = _config(_valid_telemetry(port, protocol=protocol))
        conf['routes'] = [{"action": {"pass": "applications/empty"}}]
        conf['applications'] = {
            "empty": {
                "type": "python",
                "processes": {"spare": 0},
                "path": app,
                "working_directory": app,
                "module": "wsgi",
            }
        }
        assert 'success' in client.conf(conf)

        assert _get_until_header('traceparent')['status'] == 200

        try:
            proc.wait(timeout=EXPORT_TIMEOUT)
        except subprocess.TimeoutExpired:
            pytest.fail('fake_otlp did not receive an exported span')

        with open(dump, 'rb') as f:
            body = f.read()
        assert _has_keyed_str_attr(
            body, b'unit.application.type', b'python'
        ), 'span must carry unit.application.type=python'
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
def test_otel_span_application_no_body(tmp_path):
    """A response without a body also records the application.

    It comes from the application in one message.  The router unlinks the
    RPC data, and with it the application, before it sends the header.
    """
    if not option.available['modules'].get('php'):
        pytest.skip('no php module')

    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, requests=1, dump=dump)
    try:
        # Skips when unit was built without --otel.
        _configure_or_skip(port)

        conf = _config(_valid_telemetry(port))
        conf['routes'] = [{"action": {"pass": "applications/redirect"}}]
        conf['applications'] = {
            "redirect": {
                "type": "php",
                "processes": {"spare": 0},
                "root": f'{option.test_dir}/php/redirect',
                "script": "index.php",
            }
        }
        assert 'success' in client.conf(conf)

        for _ in range(150):
            resp = client.get()
            if 'traceparent' in _response_headers_lower(resp):
                break
            time.sleep(0.1)
        assert resp['status'] == 302

        try:
            proc.wait(timeout=EXPORT_TIMEOUT)
        except subprocess.TimeoutExpired:
            pytest.fail('fake_otlp did not receive an exported span')

        with open(dump, 'rb') as f:
            body = f.read()
        assert _has_keyed_str_attr(
            body, b'unit.application.name', b'redirect'
        ), 'span must carry unit.application.name=redirect'
        assert _has_keyed_str_attr(
            body, b'unit.application.type', b'php'
        ), 'span must carry unit.application.type=php'
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_span_5xx_status(tmp_path, protocol):
    """A 5xx response is still traced and the span records the error status.

    http.response.status_code is an OTLP *integer* attribute, so 503 travels as
    a varint rather than the ASCII bytes `503`: in AnyValue, int_value is field
    3, giving tag 0x18 followed by varint 503 (0xf7 0x03). Asserting on those
    bytes is what distinguishes a correctly typed integer attribute from the
    stringified one the semantic conventions do not ask for.

    Per the 1.35.6 fix, 503 >= 500 also marks the span Status::Error
    (nxt_otel_rs_set_error); that enum is not asserted here (it is a protobuf
    enum, not a literal).
    """
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    # Run forever and accumulate every export into the dump, so the readiness
    # phase (200 spans) does not consume a one-shot budget before the 503 span.
    proc = _run_fake_otlp(port, dump=dump, protocol=protocol)
    try:
        _configure_or_skip(port, protocol=protocol)

        # OTel inits asynchronously; wait until the tracer is ready on the
        # default 200 route (traceparent injected) before the error path.
        ready = _get_until_header('traceparent')
        assert (
            ready['status'] == 200
            and 'traceparent' in _response_headers_lower(ready)
        ), 'tracer did not become ready'

        assert 'success' in client.conf(
            '503', 'routes/0/action/return'
        ), 'switch route to return 503'

        # Fire 503s until the error span reaches the collector. The wait
        # condition is the same keyed check as the assertion below: a bare
        # substring search would also match a trace id or timestamp that
        # happens to contain these bytes, ending the poll before the 503 span
        # was actually exported.
        body = b''
        found = False
        for _ in range(int(EXPORT_TIMEOUT * 10)):
            resp = client.get()
            assert resp['status'] == 503, f'expected 503: {resp}'

            # The exporter may not have created the dump on the first pass.
            if os.path.exists(dump):
                with open(dump, 'rb') as f:
                    body = f.read()

                if _has_keyed_int_attr(body, STATUS_CODE_KEY, 503):
                    found = True
                    break

            time.sleep(0.1)

        assert STATUS_CODE_KEY in body, 'status_code attr missing'
        assert found, (
            'http.response.status_code must carry 503 as an int_value varint; '
            'a span with that attribute was never exported'
        )

        # The readiness spans are still in the same dump and carry int_value
        # 200, which confirms the keyed search discriminates by value rather
        # than merely finding the key.
        assert _has_keyed_int_attr(body, STATUS_CODE_KEY, 200), (
            'readiness spans should still carry status_code=200'
        )
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_traceparent_in_response(protocol):
    """FreeUnit injects a traceparent header into the response."""
    port = _get_free_port()
    proc = _run_fake_otlp(port, protocol=protocol)  # run forever, absorb exports
    try:
        _configure_or_skip(port, protocol=protocol)

        resp = _get_until_header('traceparent')
        assert resp['status'] == 200
        assert 'traceparent' in _response_headers_lower(resp), (
            'response must carry a traceparent header'
        )
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_traceparent_inherited(tmp_path, protocol):
    """An incoming traceparent is continued: the exported span keeps its
    trace id, and the traceparent handed onward (echoed in the response,
    and by extension forwarded to any peer/app) carries FreeUnit's own span
    id as parent-id -- not the client's original parent-id -- so that a
    downstream span is a child of FreeUnit's span, not a sibling of it."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, requests=1, dump=dump, protocol=protocol)
    try:
        _configure_or_skip(port, protocol=protocol)

        resp = _get_until_header(
            'traceparent',
            headers={
                'Host': 'localhost',
                'traceparent': f'00-{TRACE_ID}-{PARENT_ID}-01',
                'Connection': 'close',
            },
        )
        assert resp['status'] == 200
        # FreeUnit echoes the inherited traceparent back in the response.
        echoed = _response_headers_lower(resp).get('traceparent', '')
        assert TRACE_ID in echoed
        assert PARENT_ID not in echoed, (
            'the echoed/forwarded traceparent must not carry the client\'s '
            'original parent-id'
        )
        echoed_parent_id = echoed.split('-')[2]

        try:
            proc.wait(timeout=EXPORT_TIMEOUT)
        except subprocess.TimeoutExpired:
            pytest.fail('fake_otlp did not receive an exported span')

        with open(dump, 'rb') as f:
            body = f.read()
        # The trace id is encoded as 16 raw bytes in the OTLP protobuf payload.
        assert bytes.fromhex(TRACE_ID) in body, (
            'exported span must keep the inherited trace id'
        )
        # And the span id FreeUnit exported for itself is the same span id it
        # handed onward as parent-id -- proof that the forwarded traceparent
        # names FreeUnit's own span, not a copy of the inbound one.
        assert bytes.fromhex(echoed_parent_id) in body, (
            'the parent-id handed onward must be the id of the span FreeUnit '
            'itself exported'
        )
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
def test_otel_traceparent_inherited_split_header(tmp_path):
    """The inbound traceparent is kept when the request header arrives in
    two TCP reads and traceparent is in the second one.

    The span must start only after the whole header is parsed. Before the
    fix, nxt_h1p_conn_request_init() started it after the first read, so the
    span got a new trace id and the traceparent was ignored.

    The span is created late, but it must start when the request arrived:
    its duration must cover the gap between the two writes."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, dump=dump)
    try:
        _configure_or_skip(port)

        # Wait for the tracer before the request under test.
        assert _get_until_header('traceparent')['status'] == 200

        sock = socket.create_connection(('127.0.0.1', port_map.port(8080)))
        try:
            sock.sendall(b'GET / HTTP/1.1\r\nHost: localhost\r\n')
            time.sleep(HEADER_GAP)
            sock.sendall(
                f'traceparent: 00-{TRACE_ID}-{PARENT_ID}-01\r\n'
                'Connection: close\r\n\r\n'.encode()
            )
            resp = b''
            while True:
                data = sock.recv(4096)
                if not data:
                    break
                resp += data
        finally:
            sock.close()

        head = resp.split(b'\r\n\r\n', 1)[0].decode().lower()
        assert head.startswith('http/1.1 200'), head
        echoed = re.search(r'^traceparent: ([^\r\n]+)', head, re.M)
        assert echoed is not None, head
        assert echoed.group(1).split('-')[1] == TRACE_ID, (
            f'echoed traceparent {echoed.group(1)} must keep the inbound '
            f'trace id {TRACE_ID}'
        )

        want = bytes.fromhex(TRACE_ID)
        body = _wait_for_trace(dump, want)
        assert want in body, 'exported span must keep the inherited trace id'

        start, end = _span_times(body, want)
        assert end - start >= HEADER_GAP_MIN_NS, (
            f'span duration {end - start} ns must cover the {HEADER_GAP} s '
            'gap between the two header writes'
        )
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
def test_otel_split_header_400_span(tmp_path):
    """A header that arrives in parts and then fails to parse still gets a
    span with status 400 and the inbound trace id.

    The error comes before nxt_http_request_start(), so the span does not
    exist yet. nxt_otel_request_error_path() must start it from the fields
    parsed so far."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, dump=dump)
    try:
        _configure_or_skip(port)

        # Wait for the tracer before the request under test.
        assert _get_until_header('traceparent')['status'] == 200

        sock = socket.create_connection(('127.0.0.1', port_map.port(8080)))
        try:
            sock.sendall(
                b'GET / HTTP/1.1\r\nHost: localhost\r\n'
                + f'traceparent: 00-{TRACE_ID}-{PARENT_ID}-01\r\n'.encode()
            )
            time.sleep(0.3)
            sock.sendall(b'bad header line\r\n\r\n')
            resp = b''
            while True:
                data = sock.recv(4096)
                if not data:
                    break
                resp += data
        finally:
            sock.close()

        assert resp.startswith(b'HTTP/1.1 400'), resp[:64]

        want = bytes.fromhex(TRACE_ID)
        body = _wait_for_trace(dump, want)
        assert want in body, 'the 400 span must keep the inbound trace id'
        span = body[body.find(want):]
        assert _has_keyed_int_attr(span, STATUS_CODE_KEY, 400), (
            'the 400 span must carry http.response.status_code 400'
        )
        assert b'error.type' not in span
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
def test_otel_bad_chunk_400_span(tmp_path):
    """A request that fails while its body is read still gets a span with
    the inbound trace id, the request attributes and status 400.

    The header arrives in two writes, with traceparent in the second one, so
    the span must not start before the header is complete. The header is
    complete when the bad chunk arrives, so the span is in HEADER state.
    nxt_otel_request_error_path() must add the request attributes before it
    ends the span."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, dump=dump)
    try:
        _configure_or_skip(port)
        # Without chunked_transform the router answers 411 before it
        # reads the body.
        assert 'success' in client.conf(
            {'chunked_transform': True}, 'settings/http'
        )

        # Wait for the tracer before the request under test.
        assert _get_until_header('traceparent')['status'] == 200

        sock = socket.create_connection(('127.0.0.1', port_map.port(8080)))
        try:
            sock.sendall(
                b'POST / HTTP/1.1\r\nHost: localhost\r\n'
                b'Transfer-Encoding: chunked\r\n'
            )
            time.sleep(0.3)
            sock.sendall(
                f'traceparent: 00-{TRACE_ID}-{PARENT_ID}-01\r\n\r\n'.encode()
            )
            time.sleep(0.3)
            sock.sendall(b'zz\r\nbad\r\n0\r\n\r\n')
            resp = b''
            while True:
                data = sock.recv(4096)
                if not data:
                    break
                resp += data
        finally:
            sock.close()

        assert resp.startswith(b'HTTP/1.1 400'), resp[:64]

        want = bytes.fromhex(TRACE_ID)
        body = _wait_for_trace(dump, want)
        assert want in body, 'the 400 span must keep the inbound trace id'
        span = body[body.find(want):]
        assert b'http.request.method' in span, (
            'the 400 span must carry the request attributes'
        )
        assert _has_keyed_int_attr(span, STATUS_CODE_KEY, 400), (
            'the 400 span must carry http.response.status_code 400'
        )
        assert b'error.type' not in span
    finally:
        _kill(proc)


def _span_name(name):
    """Encode Span.name, field 5 of Span, as it appears on the wire."""
    return b'\x2a' + bytes([len(name)]) + name


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_span_semconv_request(tmp_path, protocol):
    """The span is named after the method, keeps only the keys of the query,
    and takes "server.port" from the Host header."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, dump=dump, protocol=protocol)
    try:
        _configure_or_skip(port, protocol=protocol)
        assert _get_until_header('traceparent')['status'] == 200

        resp = client.get(
            url='/path?token=s3cr3t-value&page=2&s3cr3t==',
            headers={
                'Host': 'example.com:4443',
                'traceparent': f'00-{TRACE_ID}-{PARENT_ID}-01',
                'Connection': 'close',
            },
        )
        assert resp['status'] == 200

        want = bytes.fromhex(TRACE_ID)
        body = _wait_for_trace(dump, want)
        assert want in body, 'the span must be exported'
        span = body[body.find(want):]

        assert _has_keyed_str_attr(span, b'http.request.method', b'GET')
        # Longer than the window that _has_keyed_str_attr() looks into.
        assert b'url.query' in span
        assert (
            _otlp_str_value(b'token=REDACTED&page=REDACTED&REDACTED') in span
        )
        assert _has_keyed_int_attr(span, b'server.port', 4443)
        assert _span_name(b'GET') in span
        assert b's3cr3t' not in body, 'no query value may leave the server'
        assert b'error.type' not in span
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
def test_otel_span_unknown_method_and_error_type(tmp_path):
    """An unknown method is "_OTHER" and keeps its text in
    "http.request.method_original"; a 5xx sets "error.type"."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, dump=dump)
    try:
        _configure_or_skip(port)
        assert _get_until_header('traceparent')['status'] == 200
        assert 'success' in client.conf('503', 'routes/0/action/return')

        resp = client.http(
            'PROPFIND',
            headers={
                'Host': 'localhost',
                'traceparent': f'00-{TRACE_ID}-{PARENT_ID}-01',
                'Connection': 'close',
            },
        )
        assert resp['status'] == 503

        want = bytes.fromhex(TRACE_ID)
        body = _wait_for_trace(dump, want)
        assert want in body, 'the span must be exported'
        span = body[body.find(want):]

        assert _has_keyed_str_attr(span, b'http.request.method', b'_OTHER')
        assert _has_keyed_str_attr(
            span, b'http.request.method_original', b'PROPFIND'
        )
        assert _has_keyed_str_attr(span, b'error.type', b'503')
        assert _has_keyed_int_attr(span, b'server.port', 80)
        assert _span_name(b'HTTP') in span
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
def test_otel_body_disconnect_span(tmp_path):
    """A client that closes the connection while its body is read still
    gets a span with the inbound trace id and the request attributes.

    The header arrives in two writes, with traceparent in the second one, so
    the span must not start before the header is complete. The span is in
    HEADER state at the close. nxt_h1p_conn_request_error() must add the
    attributes before the pool cleanup ends the span."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, dump=dump)
    try:
        _configure_or_skip(port)

        # Wait for the tracer before the request under test.
        assert _get_until_header('traceparent')['status'] == 200

        sock = socket.create_connection(('127.0.0.1', port_map.port(8080)))
        sock.sendall(
            b'POST / HTTP/1.1\r\nHost: localhost\r\n'
            b'Content-Length: 100\r\n'
        )
        time.sleep(0.3)
        sock.sendall(
            f'traceparent: 00-{TRACE_ID}-{PARENT_ID}-01\r\n\r\n'.encode()
        )
        time.sleep(0.3)
        sock.sendall(b'x' * 10)
        time.sleep(0.3)
        sock.close()

        want = bytes.fromhex(TRACE_ID)
        body = _wait_for_trace(dump, want)
        assert want in body, 'the span must keep the inbound trace id'
        span = body[body.find(want):]
        assert b'http.request.method' in span, (
            'the span must carry the request attributes'
        )
        assert _has_keyed_str_attr(span, b'error.type', b'aborted')
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
def test_otel_header_timeout_408_span(tmp_path):
    """A header that never completes gets a 408 after header_read_timeout,
    and the 408 span has the inbound trace id, the request attributes, the
    status 408, and a duration that covers the wait.

    The span does not exist when the timer fires: nxt_otel_request_error_path()
    must start it from the fields parsed so far, and its start must be the
    arrival of the request, not the creation of the span."""
    port = _get_free_port()
    dump = str(tmp_path / 'otlp_dump.bin')
    proc = _run_fake_otlp(port, dump=dump)
    try:
        _configure_or_skip(port)
        assert 'success' in client.conf(
            {'header_read_timeout': 1}, 'settings/http'
        )

        # Wait for the tracer before the request under test.
        assert _get_until_header('traceparent')['status'] == 200

        sock = socket.create_connection(('127.0.0.1', port_map.port(8080)))
        try:
            sock.sendall(
                b'GET / HTTP/1.1\r\nHost: localhost\r\n'
                + f'traceparent: 00-{TRACE_ID}-{PARENT_ID}-01\r\n'.encode()
            )
            sock.settimeout(10)
            resp = b''
            while True:
                data = sock.recv(4096)
                if not data:
                    break
                resp += data
        finally:
            sock.close()

        assert resp.startswith(b'HTTP/1.1 408'), resp[:64]

        want = bytes.fromhex(TRACE_ID)
        body = _wait_for_trace(dump, want)
        assert want in body, 'the 408 span must keep the inbound trace id'
        span = body[body.find(want):]
        assert b'http.request.method' in span, (
            'the 408 span must carry the request attributes'
        )
        assert _has_keyed_int_attr(span, STATUS_CODE_KEY, 408), (
            'the 408 span must carry http.response.status_code 408'
        )

        start, end = _span_times(body, want)
        assert 900_000_000 <= end - start < 10_000_000_000, (
            f'span duration {end - start} ns must cover the 1 s '
            'header_read_timeout'
        )
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_sampling_zero_exports_nothing(protocol):
    """sampling_ratio=0 → a new root trace is not sampled and never exported."""
    port = _get_free_port()
    proc = _run_fake_otlp(port, requests=1, protocol=protocol)
    try:
        _configure_or_skip(port, sampling_ratio=0.0, protocol=protocol)

        assert client.get()['status'] == 200

        try:
            # exceed the flush interval; nothing should ever arrive
            proc.wait(timeout=SAMPLING_CHECK_TIMEOUT)
            pytest.fail('fake_otlp received a span despite sampling_ratio=0')
        except subprocess.TimeoutExpired:
            pass  # expected — no export
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_sampling_zero_still_propagates(protocol):
    """sampling_ratio=0 → nothing is exported, but context still propagates.

    The request path skips the attribute work for a span the sampler dropped
    (nxt_otel_span_add_headers, src/nxt_otel.c). Propagation sits outside that
    gate on purpose: W3C Trace Context requires the traceparent to reach the
    peer and the application whatever the sampling decision was, so a
    downstream service can join -- or knowingly decline to join -- the trace.
    """
    port = _get_free_port()
    proc = _run_fake_otlp(port, protocol=protocol)  # run forever, absorb exports
    try:
        _configure_or_skip(port, sampling_ratio=0.0, protocol=protocol)

        resp = _get_until_header('traceparent')
        assert resp['status'] == 200
        assert 'traceparent' in _response_headers_lower(resp), (
            'an unsampled request must still carry a traceparent header'
        )
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_traceparent_malformed(protocol):
    """A malformed inbound traceparent is ignored and the trace restarted.

    W3C Trace Context §3.2.2.3 requires an unparseable traceparent to be
    ignored and the trace restarted, never to reject the request. The header is
    client-supplied, so failing the request turns a bad header into a trivial
    availability attack (every request 500s). Regression guard for the fix in
    nxt_otel_parse_traceparent (src/nxt_otel.c): the request must be served
    (200) AND still traced with a fresh root span (a new traceparent is injected
    into the response), not served with telemetry silently disabled.
    """
    port = _get_free_port()
    proc = _run_fake_otlp(port, protocol=protocol)  # run forever, absorb exports
    try:
        _configure_or_skip(port, protocol=protocol)

        # Ensure the tracer is actually live before probing, so the malformed
        # header exercises the parse callback rather than being skipped while
        # OTel is still initialising.
        assert _get_until_header('traceparent')['status'] == 200

        # Wrong length, wrong shape, and content-invalid values (correct
        # 55-char shape but non-hex/uppercase segments, all-zero ids, the
        # forbidden "ff" version, or a misplaced hyphen) all take the
        # error_state path in the parser; each must be served 200 and get a
        # fresh, non-inherited traceparent in the response. The probe retries
        # via _get_until_header: OTel re-inits asynchronously on config change,
        # so a single-shot probe can race the tracer swap and go through
        # untraced. A regression is not masked — telemetry silently disabled
        # never yields a traceparent, so the poll drains and `injected` stays
        # empty.
        for bad in [
            'x',
            'this-is-not-a-valid-traceparent',
            '00-tooshort-01',
            f'zz-{TRACE_ID}-{PARENT_ID}-01',  # non-hex version
            f'00-{TRACE_ID.upper()}-{PARENT_ID}-01',  # uppercase: not HEXDIGLC
            f'00-{"0" * 32}-{PARENT_ID}-01',  # all-zero trace id
            f'00-{TRACE_ID}-{"0" * 16}-01',  # all-zero parent id
            f'ff-{TRACE_ID}-{PARENT_ID}-01',  # forbidden version
            f'00-{TRACE_ID[:-1]}-{PARENT_ID}-0-1',  # shifted hyphen, len 55
        ]:
            resp = _get_until_header(
                'traceparent',
                headers={
                    'Host': 'localhost',
                    'traceparent': bad,
                    'Connection': 'close',
                },
            )
            assert resp['status'] == 200, (
                f'malformed traceparent {bad!r} must be served, not 500'
            )
            injected = _response_headers_lower(resp).get('traceparent', '')
            assert injected, (
                f'malformed traceparent {bad!r} must restart the trace '
                f'(fresh traceparent injected), not disable telemetry'
            )
            assert not injected.startswith('00-00000000000000000000000000000000'), (
                f'restarted traceparent must carry a real trace id: {injected!r}'
            )
            assert TRACE_ID not in injected, (
                f'content-invalid traceparent {bad!r} must not be inherited'
            )

        # A well-formed traceparent is still inherited (control case): the
        # response echoes the incoming trace id. Retried like the probes above
        # (the async tracer swap can land at any point inside the test); an
        # inheritance regression still fails — a restarted trace echoes a
        # different id than TRACE_ID.
        resp = _get_until_header(
            'traceparent',
            headers={
                'Host': 'localhost',
                'traceparent': f'00-{TRACE_ID}-{PARENT_ID}-01',
                'Connection': 'close',
            },
        )
        assert resp['status'] == 200, 'valid traceparent must be served'
        assert TRACE_ID in _response_headers_lower(resp).get('traceparent', ''), (
            'valid traceparent must be inherited, not restarted'
        )
    finally:
        _kill(proc)


def _run_capture_server(server_port, capture_file):
    """A raw upstream that appends each request it receives to capture_file."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(('', server_port))
    sock.listen(5)

    resp = b'HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n'

    while True:
        conn, _ = sock.accept()

        # Read until end-of-headers: a short recv() is NOT end-of-message, and
        # the traceparent unit injects is appended last in the field list, so
        # a capture truncated at a segment boundary loses exactly that header.
        # All requests here are body-less GETs, so end-of-headers ends the
        # message.
        data = b''
        while b'\r\n\r\n' not in data:
            part = conn.recv(4096)
            if not part:
                break
            data += part

        with open(capture_file, 'ab') as f:
            f.write(data + b'\n===END===\n')

        conn.sendall(resp)
        conn.close()


def _configure_proxy_or_skip(collector_port, upstream_port, protocol='http'):
    """Apply a telemetry + proxy config, skipping cleanly on a non-otel build."""
    conf = client.conf(
        {
            "settings": {
                "telemetry": _valid_telemetry(collector_port, protocol=protocol)
            },
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {"action": {"proxy": f"http://127.0.0.1:{upstream_port}"}}
            ],
            "applications": {},
        }
    )
    if 'success' in conf:
        return
    if 'telemetry' in str(conf).lower():
        pytest.skip('unit built without --otel')
    pytest.fail(f'proxy + telemetry config rejected: {conf}')


def _forwarded_headers(capture_file, marker, name):
    """The values of header `name` in the captured proxied request with marker.

    The client.get that sends the probe only returns after the upstream has
    answered, so the forwarded request is already on disk; a short sleep guards
    the file append that races the socket write.
    """
    time.sleep(0.5)
    blocks = capture_file.read_bytes().decode(errors='replace').split('===END===')
    probe = [b for b in blocks if marker in b.lower()]
    assert probe, 'proxied request carrying the probe marker was not captured'
    return re.findall(rf'(?im)^{name}:[ \t]*(.+?)[ \t\r]*$', probe[-1])


def _forwarded_traceparents(capture_file, marker):
    return _forwarded_headers(capture_file, marker, 'traceparent')


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_traceparent_malformed_not_forwarded(tmp_path, protocol):
    """The bad traceparent is not forwarded alongside the restarted one.

    Restarting the trace makes nxt_otel_propagate_header() append a fresh
    traceparent to the proxied/app request. The original malformed header must
    be dropped (field->skip), otherwise a proxied peer or the application
    receives two traceparent headers — the bad one and the new one — and a
    downstream reader keying on the first is misled. Regression guard for the
    field->skip part of the fix in nxt_otel_parse_traceparent.
    """
    upstream_port = _get_free_port()
    capture = tmp_path / 'forwarded.txt'
    run_process(_run_capture_server, upstream_port, str(capture))
    waitforsocket(upstream_port)

    collector_port = _get_free_port()
    proc = _run_fake_otlp(collector_port, protocol=protocol)
    try:
        _configure_proxy_or_skip(collector_port, upstream_port, protocol)

        # Warm the tracer so the probe request actually restarts a trace.
        assert _get_until_header('traceparent')['status'] == 200

        # The probe goes through _get_until_header too: OTel re-inits
        # asynchronously on every config change, so a single-shot probe can
        # race the tracer swap and go through untraced (no injection at all).
        # A traced probe always carries a response traceparent, so polling for
        # it retries only raced attempts and cannot mask a regression.
        marker = 'otel-malformed-probe'
        resp = _get_until_header(
            'traceparent',
            headers={
                'Host': 'localhost',
                'traceparent': 'x',
                'X-Probe': marker,
                'Connection': 'close',
            },
        )
        assert resp['status'] == 200

        forwarded = _forwarded_traceparents(capture, marker)
        assert len(forwarded) == 1, (
            f'exactly one traceparent must be forwarded, got {forwarded}'
        )
        assert forwarded[0] != 'x', (
            f'the malformed traceparent must not be forwarded: {forwarded}'
        )
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
@pytest.mark.parametrize('order', ['valid_first', 'malformed_first'])
def test_otel_traceparent_duplicate_valid_preserved(tmp_path, protocol, order):
    """A valid traceparent is kept when a duplicate malformed one is present.

    Header fields are parsed in wire order, so a malformed duplicate must not
    discard context already accepted from a valid traceparent (in either
    order). The valid trace id is inherited (echoed in the response) and exactly
    that one traceparent is forwarded downstream — never the malformed
    duplicate, never a second restarted header.
    """
    valid = f'00-{TRACE_ID}-{PARENT_ID}-01'
    traceparent = [valid, 'x'] if order == 'valid_first' else ['x', valid]

    upstream_port = _get_free_port()
    capture = tmp_path / 'forwarded.txt'
    run_process(_run_capture_server, upstream_port, str(capture))
    waitforsocket(upstream_port)

    collector_port = _get_free_port()
    proc = _run_fake_otlp(collector_port, protocol=protocol)
    try:
        _configure_proxy_or_skip(collector_port, upstream_port, protocol)

        assert _get_until_header('traceparent')['status'] == 200

        # Retry the probe across the async tracer re-init (see the malformed
        # test above); an inheritance regression still fails: the traced
        # response would carry a restarted (wrong) trace id, not TRACE_ID.
        marker = 'otel-dup-probe'
        resp = _get_until_header(
            'traceparent',
            headers={
                'Host': 'localhost',
                'traceparent': traceparent,
                'X-Probe': marker,
                'Connection': 'close',
            },
        )
        assert resp['status'] == 200
        assert TRACE_ID in _response_headers_lower(resp).get('traceparent', ''), (
            'the valid duplicate must be inherited, not restarted'
        )

        forwarded = _forwarded_traceparents(capture, marker)
        assert len(forwarded) == 1, (
            f'exactly one traceparent must be forwarded, got {forwarded}'
        )
        assert TRACE_ID in forwarded[0], (
            f'the valid trace id must be the one forwarded: {forwarded}'
        )
    finally:
        _kill(proc)


TRACESTATE = 'congo=t61rcWkgMzE'


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_tracestate_dropped_on_restart(tmp_path, protocol):
    """Inbound tracestate is dropped when the trace is restarted.

    W3C Trace Context ties tracestate to the context in traceparent. With no
    valid traceparent accepted (malformed or absent), the trace restarts and
    the stale vendor state must not seed the new root span, be forwarded
    downstream, or be echoed back — only the fresh traceparent survives.
    """
    upstream_port = _get_free_port()
    capture = tmp_path / 'forwarded.txt'
    run_process(_run_capture_server, upstream_port, str(capture))
    waitforsocket(upstream_port)

    collector_port = _get_free_port()
    proc = _run_fake_otlp(collector_port, protocol=protocol)
    try:
        _configure_proxy_or_skip(collector_port, upstream_port, protocol)

        assert _get_until_header('traceparent')['status'] == 200

        scenarios = {
            'malformed': {'traceparent': 'x', 'tracestate': TRACESTATE},
            'absent': {'tracestate': TRACESTATE},
        }
        for scenario, headers in scenarios.items():
            marker = f'otel-ts-drop-{scenario}'
            resp = _get_until_header(
                'traceparent',
                headers={
                    'Host': 'localhost',
                    'X-Probe': marker,
                    'Connection': 'close',
                    **headers,
                },
            )
            assert resp['status'] == 200
            assert 'tracestate' not in _response_headers_lower(resp), (
                f'[{scenario}] rejected tracestate must not be echoed'
            )

            assert _forwarded_headers(capture, marker, 'tracestate') == [], (
                f'[{scenario}] rejected tracestate must not be forwarded'
            )
            forwarded = _forwarded_traceparents(capture, marker)
            assert len(forwarded) == 1 and forwarded[0] != 'x', (
                f'[{scenario}] one fresh traceparent expected: {forwarded}'
            )
    finally:
        _kill(proc)


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_tracestate_preserved_on_inherit(tmp_path, protocol):
    """Inbound tracestate rides along when the traceparent is inherited."""
    upstream_port = _get_free_port()
    capture = tmp_path / 'forwarded.txt'
    run_process(_run_capture_server, upstream_port, str(capture))
    waitforsocket(upstream_port)

    collector_port = _get_free_port()
    proc = _run_fake_otlp(collector_port, protocol=protocol)
    try:
        _configure_proxy_or_skip(collector_port, upstream_port, protocol)

        assert _get_until_header('traceparent')['status'] == 200

        marker = 'otel-ts-keep'
        resp = _get_until_header(
            'traceparent',
            headers={
                'Host': 'localhost',
                'traceparent': f'00-{TRACE_ID}-{PARENT_ID}-01',
                'tracestate': TRACESTATE,
                'X-Probe': marker,
                'Connection': 'close',
            },
        )
        assert resp['status'] == 200
        assert TRACE_ID in _response_headers_lower(resp).get('traceparent', '')
        assert TRACESTATE in _response_headers_lower(resp).get(
            'tracestate', ''
        ), 'tracestate must be echoed with an inherited traceparent'

        assert _forwarded_headers(capture, marker, 'tracestate') == [
            TRACESTATE
        ], 'tracestate must be forwarded with an inherited traceparent'
    finally:
        _kill(proc)


# ---------------------------------------------------------------------------
# Config validation — guards the telemetry validators added in 1.35.6
# (src/nxt_conf_validation.c). These need no collector, so they carry no
# @_skipif_no_fake_otlp; they assert the control API accepts/rejects values
# and that a rejection comes from the validator under test (field name in the
# error), so a regression that loosens a bound can never pass silently.
# ---------------------------------------------------------------------------


def test_otel_protocol_grpc_accepted():
    """protocol "grpc" is a valid transport on any --otel build."""
    _require_otel()
    conf = client.conf(_config(_valid_telemetry(1, protocol='grpc')))
    assert 'success' in conf, f'protocol "grpc" must be accepted: {conf}'


def test_otel_protocol_invalid_rejected():
    """Only "http" and "grpc" are valid protocols."""
    _require_otel()
    tel = _valid_telemetry(1)
    tel["protocol"] = "https"
    conf = client.conf(_config(tel))
    assert 'error' in conf
    assert 'protocol' in str(conf).lower()


def test_otel_batch_size_zero_rejected():
    """batch_size must be greater than 0."""
    _require_otel()
    conf = client.conf(_config(_valid_telemetry(1, batch_size=0)))
    assert 'error' in conf
    assert 'batch_size' in str(conf).lower()


def test_otel_batch_size_too_large_rejected():
    """batch_size must not exceed 65536."""
    _require_otel()
    conf = client.conf(_config(_valid_telemetry(1, batch_size=65537)))
    assert 'error' in conf
    assert 'batch_size' in str(conf).lower()


def test_otel_batch_size_max_accepted():
    """batch_size at the 65536 upper bound is accepted."""
    _require_otel()
    conf = client.conf(_config(_valid_telemetry(1, batch_size=65536)))
    assert 'success' in conf, f'batch_size=65536 must be accepted: {conf}'


def test_otel_sampling_ratio_negative_rejected():
    """sampling_ratio below 0 must be rejected."""
    _require_otel()
    conf = client.conf(_config(_valid_telemetry(1, sampling_ratio=-0.1)))
    assert 'error' in conf
    assert 'sampling_ratio' in str(conf).lower()


def test_otel_sampling_ratio_above_one_rejected():
    """sampling_ratio above 1 must be rejected."""
    _require_otel()
    conf = client.conf(_config(_valid_telemetry(1, sampling_ratio=1.1)))
    assert 'error' in conf
    assert 'sampling_ratio' in str(conf).lower()


@pytest.mark.parametrize('ratio', [0.0, 1.0])
def test_otel_sampling_ratio_bounds_accepted(ratio):
    """sampling_ratio at the 0 and 1 boundaries is accepted."""
    _require_otel()
    conf = client.conf(_config(_valid_telemetry(1, sampling_ratio=ratio)))
    assert 'success' in conf, f'sampling_ratio={ratio} must be accepted: {conf}'


def test_otel_sampling_ratio_nonfinite_rejected():
    """A sampling_ratio that overflows to a non-finite double is rejected.

    Closest reachable proxy for the NaN-validator fix (33c7f0e0): strict JSON
    cannot express NaN, but a huge exponent (`1e400`) parses to +Inf, which
    must still land in the error path (> 1). Injected as a raw JSON number
    literal -- json.dumps() of a Python float would emit `Infinity`, testing
    the parser instead of the validator.
    """
    _require_otel()

    body = json.dumps(_config(_valid_telemetry(1)))
    body = body.replace('"sampling_ratio": 1.0', '"sampling_ratio": 1e400')
    assert '1e400' in body, 'sampling_ratio literal not injected'

    conf = client.conf(body)
    assert 'error' in conf, f'non-finite sampling_ratio must be rejected: {conf}'


def _status_telemetry():
    """The /status "telemetry" object, or None when it is absent."""
    return client.conf_get('/status').get('telemetry')


def _wait_for_spans(field, timeout=EXPORT_TIMEOUT, delay=0.1):
    """Poll /status until telemetry/spans/<field> is non-zero; return the object."""
    deadline = time.time() + timeout
    telemetry = _status_telemetry()
    while time.time() < deadline:
        if telemetry is not None and telemetry['spans'][field] > 0:
            return telemetry
        time.sleep(delay)
        telemetry = _status_telemetry()
    return telemetry


def test_otel_status_absent_without_telemetry():
    """/status carries no "telemetry" object when telemetry is not configured.

    True of a build without --otel as well, which is why this one does not
    probe for OTel support first: the absence is the contract in both cases.
    """
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"return": 200}}],
            "applications": {},
        }
    )

    assert _status_telemetry() is None


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_status_counts_exported_spans(protocol):
    """A span that reaches the collector is counted in /status (issue #219)."""
    port = _get_free_port()
    proc = _run_fake_otlp(port, protocol=protocol)
    try:
        _configure_or_skip(port, protocol=protocol)

        assert _get_until_header('traceparent')['status'] == 200

        telemetry = _wait_for_spans('exported')
        assert telemetry is not None, '/status must report telemetry when configured'
        assert telemetry['spans']['exported'] > 0, 'exported spans must be counted'
        assert telemetry['spans']['failed'] == 0, 'a live collector must not fail'
    finally:
        _kill(proc)


def test_otel_status_counts_failed_spans():
    """An export the collector refuses is counted as failed, while the process
    is still running -- the whole point of #219: before this the only signal
    was a log line at exit.
    """
    # Nothing is listening here: the export is refused, not merely slow.
    port = _get_free_port()
    _configure_or_skip(port)

    assert _get_until_header('traceparent')['status'] == 200

    telemetry = _wait_for_spans('failed')
    assert telemetry is not None, '/status must report telemetry when configured'
    assert telemetry['spans']['failed'] > 0, 'a refused export must be counted'
    assert telemetry['spans']['exported'] == 0, 'nothing can have been exported'


@_skipif_no_fake_otlp
@pytest.mark.parametrize('protocol', ['http', 'grpc'])
def test_otel_export_not_retried(tmp_path, protocol):
    """A batch the collector refuses with a retryable error is sent once.

    opentelemetry-otlp 0.33 retries such an export up to 3 times by default.
    The batch worker blocks during the retries, so FreeUnit turns them off.
    With batch_size 1 each failed span is one batch, so the collector must
    see exactly one request per failed span.
    """
    port = _get_free_port()
    dump = tmp_path / 'otlp_dump.bin'
    proc = _run_fake_otlp(port, dump=str(dump), protocol=protocol, status=503)
    try:
        _configure_or_skip(port, protocol=protocol)

        assert _get_until_header('traceparent')['status'] == 200

        telemetry = _wait_for_spans('failed')
        assert telemetry is not None, '/status must report telemetry'
        assert telemetry['spans']['failed'] > 0, 'a 503 export must fail'

        # With retries on, the last attempt of a batch comes about 1 s after
        # the first.  Wait longer than that, then compare the counts.
        time.sleep(4)

        failed = _status_telemetry()['spans']['failed']
        requests = dump.read_bytes().count(b'--fake_otlp-request-boundary--')
        assert requests == failed, (
            f'{requests} export requests for {failed} failed batches'
        )
    finally:
        _kill(proc)
