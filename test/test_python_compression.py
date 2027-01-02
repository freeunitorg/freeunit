import gzip
import re
import socket
import struct
import threading
import time
import zlib
from pathlib import Path

import pytest

from unit.applications.lang.python import ApplicationPython
from unit.compression import zstd_decompress, zstd_stream_decoder
from unit import port as port_map

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()

ENCODINGS = ['gzip', 'deflate', 'zstd', 'br']

# Concurrent responses per test.  The bug needs two responses on one router
# thread, and the router has one thread per CPU.  On 8 CPUs, 24 responses
# made the test fail in each of 10 runs before the fix.
CONCURRENCY = 24
PARTS = 8
SIZE = 4096

TOKEN = re.compile(rb'<(\d{6})>')


def decoder(encoding):
    """Returns a function that decodes a whole body, or skips the test."""

    if encoding == 'gzip':
        return gzip.decompress

    if encoding == 'deflate':
        return zlib.decompress

    if encoding == 'zstd':
        return zstd_decompress

    return pytest.importorskip('brotli').decompress


def setup_compression(encoding, **kwargs):
    client.load('compression_stream', threads=32, **kwargs)

    resp = client.conf(
        {
            "http": {
                "compression": {
                    "types": ["text/plain"],
                    "compressors": [{"encoding": encoding}],
                }
            }
        },
        'settings',
    )

    if 'success' in resp:
        return

    if 'supported compressor' in resp.get('detail', ''):
        pytest.skip(f'unit built without {encoding} compression support')

    pytest.fail(f'could not configure compression: {resp}')


# The app sleeps "delay" seconds between writes, so the responses on one
# router thread take turns.  The stream tests depend on that: a machine that
# finishes a response in one turn can pass them without the fix.  Before the
# fix, 10 of 10 runs failed, with 21 to 24 of 24 bodies bad.
def request_headers(rid, encoding, parts, delay=0.02):
    return {
        'Host': 'localhost',
        'Accept-Encoding': encoding,
        'X-Id': str(rid),
        'X-Parts': str(parts),
        'X-Size': str(SIZE),
        'X-Delay': str(delay),
        'Connection': 'close',
    }


def expected(rid, parts=PARTS):
    token = b'<%06d>' % rid

    return (token * (SIZE // len(token) + 1))[:SIZE] * parts


def dechunk(data):
    body = b''

    while True:
        end = data.find(b'\r\n')
        if end == -1:
            raise ValueError('the response ends before its last chunk')

        size = int(data[:end], 16)
        if size == 0:
            return body

        chunk = data[end + 2 : end + 2 + size]
        if len(chunk) != size:
            raise ValueError('the response ends inside a chunk')

        body += chunk
        data = data[end + 2 + size + 2 :]


def fetch(rid, encoding, extra=None):
    # latin1 maps each byte to one character, so encoding back gives the
    # compressed bytes exactly.
    resp = client.get(
        headers={**request_headers(rid, encoding, PARTS), **(extra or {})},
        raw_resp=True,
        encoding='latin1',
        read_buffer_size=65536,
    )

    head, _, body = resp.partition('\r\n\r\n')
    lines = head.split('\r\n')

    headers = {}
    for line in lines[1:]:
        name, _, value = line.partition(':')
        headers[name.strip()] = value.strip()

    return int(lines[0].split()[1]), headers, body.encode('latin1')


def check(rid, encoding, decode, extra=None, want=None):
    """Returns None for a correct response, else what is wrong with it."""

    status, headers, body = fetch(rid, encoding, extra)

    if status != 200:
        return f'status {status}'

    for name, value in (want or {}).items():
        if headers.get(name) != value:
            return f'{name} is {str(headers.get(name))[:40]!r}'

    if headers.get('Content-Encoding') != encoding:
        return f'Content-Encoding {headers.get("Content-Encoding")}'

    # The length of the coded body is not known in advance, so the router
    # sends it chunked.
    try:
        if headers.get('Transfer-Encoding') == 'chunked':
            body = dechunk(body)

        data = decode(body)
    except Exception as e:  # pylint: disable=broad-except
        return f'not valid {encoding}: {e!r}'

    foreign = {int(m) for m in TOKEN.findall(data)} - {rid}
    if foreign:
        return f'holds bytes of requests {sorted(foreign)[:4]}'

    if data != expected(rid):
        return f'{len(data)} bytes, expected {len(expected(rid))}'

    return None


def burst(encoding, decode, first_rid):
    """Sends CONCURRENCY requests at once; returns the bad responses."""

    results = {}
    barrier = threading.Barrier(CONCURRENCY)

    def worker(rid):
        try:
            barrier.wait(timeout=30)
            results[rid] = check(rid, encoding, decode)
        except BaseException as e:  # pylint: disable=broad-except
            results[rid] = repr(e)

    threads = [
        threading.Thread(target=worker, args=(rid,))
        for rid in range(first_rid, first_rid + CONCURRENCY)
    ]

    for t in threads:
        t.start()

    for t in threads:
        t.join(timeout=120)

    assert len(results) == CONCURRENCY, 'every request finished'

    return {rid: why for rid, why in sorted(results.items()) if why}


def describe(bad):
    return f'{len(bad)} of {CONCURRENCY} bad, first: {list(bad.items())[:3]}'


def start_streams(encoding, parts, delay):
    """Starts 4 compressed responses and waits for the header of each."""

    socks = []

    for rid in range(1001, 1005):
        sock = client.get(
            headers=request_headers(rid, encoding, parts, delay),
            no_recv=True,
        )
        sock.settimeout(30)
        socks.append(sock)

    # The router initialises the stream before it sends the header.  The
    # empty line at the end of the header goes out with the first chunk, so
    # do not wait for it.
    coded = b'\r\nContent-Encoding: ' + encoding.encode() + b'\r\n'

    for sock in socks:
        data = b''
        while coded not in data:
            part = sock.recv(4096)
            assert part, 'the response starts'
            data += part

    return socks


def burst_with(encoding, decode, action):
    """Runs action() while a burst of responses streams."""

    result = {}

    def run_burst():
        result['bad'] = burst(encoding, decode, 1)

    t = threading.Thread(target=run_burst)
    t.start()

    # Let the responses of the burst start to stream.
    time.sleep(0.05)

    action()

    t.join(timeout=120)

    assert 'bad' in result, 'the burst finished'

    return result['bad']


@pytest.mark.parametrize('encoding', ENCODINGS)
def test_python_compression_concurrent_streams(encoding):
    # The compressor state was one object per router thread.  A response that
    # is compressed in several event loop turns shared it with each other
    # response on that thread.  A client then got invalid data, the bytes of
    # another response, or a router crash.
    decode = decoder(encoding)
    setup_compression(encoding)

    bad = burst(encoding, decode, 1)

    assert not bad, describe(bad)


def stream_decoder(encoding):
    """Returns a function that decodes the next bytes of a body, or skips."""

    if encoding == 'gzip':
        return zlib.decompressobj(16 + zlib.MAX_WBITS).decompress

    if encoding == 'deflate':
        return zlib.decompressobj().decompress

    if encoding == 'zstd':
        return zstd_stream_decoder()

    return pytest.importorskip('brotli').Decompressor().process


@pytest.mark.parametrize('length', ['known', 'none'])
@pytest.mark.parametrize('encoding', ENCODINGS)
def test_python_compression_part_flushed(encoding, length, temp_dir):
    # Each part of a streamed response must reach the client compressed and
    # complete before the next part is written (#788).  zstd held its output
    # until a full 128 KiB block or the end of the response.  With no
    # Content-Length (#856), only the last buffer ends the stream.
    decode = stream_decoder(encoding)
    setup_compression(encoding)

    rid = 2001 if length == 'known' else 3002
    headers = request_headers(rid, encoding, parts=2, delay=0)
    headers['X-Gate'] = gate = f'{temp_dir}/part.gate'
    if length == 'none':
        headers['X-Content-Length'] = 'none'

    sock = client.get(headers=headers, no_recv=True)

    try:
        sock.settimeout(30)

        data = b''
        while b'\r\n\r\n' not in data:
            part = sock.recv(4096)
            assert part, 'the response starts'
            data += part

        head, _, data = data.partition(b'\r\n\r\n')
        assert b'Transfer-Encoding: chunked' in head, 'chunked'
        assert b'Content-Encoding: ' + encoding.encode() in head, 'coded'

        sock.settimeout(1)

        # The application writes the second part only when the gate file
        # exists.  Decode each complete chunk: the first part must arrive
        # before that.
        decoded = b''
        deadline = time.monotonic() + 10

        while time.monotonic() < deadline:
            while True:
                # The CRLF after the data of a chunk can come with the
                # next one.
                if data.startswith(b'\r\n'):
                    data = data[2:]

                end = data.find(b'\r\n')
                if end == -1:
                    break

                size = int(data[:end], 16)
                if len(data) < end + 2 + size:
                    break

                assert size != 0, 'the response is still streaming'

                decoded += decode(data[end + 2 : end + 2 + size])
                data = data[end + 2 + size :]

            if len(decoded) >= SIZE:
                break

            try:
                part = sock.recv(4096)
            except socket.timeout:
                continue

            assert part, 'the response is still streaming'
            data += part

    finally:
        # Let the application end.
        Path(gate).touch()
        sock.close()

    assert decoded == expected(rid, parts=1), 'the first part, decoded'


@pytest.mark.parametrize('encoding', ENCODINGS)
def test_python_compression_client_close(encoding):
    # Clients that close the connection in the middle of a compressed body,
    # while other compressed responses stream.  The router must free the
    # stream of each closed response (an ASan build reports a leak if it does
    # not), and must not free or use the stream of another response.
    decode = decoder(encoding)
    setup_compression(encoding)

    socks = start_streams(encoding, 40, 0.02)

    def reset():
        for sock in socks:
            sock.setsockopt(
                socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0)
            )
            sock.close()

    bad = burst_with(encoding, decode, reset)

    assert not bad, describe(bad)

    # The application ends the closed responses after 40 parts.  Wait for
    # that, then check that the router still serves a correct response.
    time.sleep(1)

    assert check(2001, encoding, decode) is None, 'response after the close'


@pytest.mark.parametrize('encoding', ENCODINGS)
def test_python_compression_app_timeout(encoding):
    # The application stops for longer than "limits": {"timeout"} in the
    # middle of a compressed body.  The router then closes the connection,
    # and must free the stream of the response.
    decode = decoder(encoding)
    setup_compression(encoding, limits={"timeout": 1})

    socks = start_streams(encoding, 2, 2)

    bad = burst_with(encoding, decode, lambda: None)

    assert not bad, describe(bad)

    for sock in socks:
        data = b''
        while True:
            part = sock.recv(65536)
            if not part:
                break
            data += part

        sock.close()

        assert not data.endswith(b'0\r\n\r\n'), 'the response is cut'

    # The application ends the slow responses 2 seconds after it starts
    # them.  Wait for that, then check a response again.
    time.sleep(1)

    assert check(2001, encoding, decode) is None, 'response after the timeout'


@pytest.mark.parametrize('encoding', ENCODINGS)
def test_python_compression_large_header(encoding):
    # libunit sends a response buffer over 1024 bytes (the status, the field
    # descriptors and the field bytes) to the router through shared memory.
    # The WSGI module sends the headers with the first body write, so libunit
    # puts the first body part into the same message, behind the fields.  The
    # router must compress that part like the parts after it, and end the
    # stream after the last part.  Before the fix, the first part went out
    # uncompressed, and the stream had no end.  The large field must come
    # back, which shows that the headers took the shared memory path.
    decode = decoder(encoding)
    setup_compression(encoding)

    bad = check(
        3001, encoding, decode, {'X-Pad': '2048'}, {'X-Pad': 'p' * 2048}
    )

    assert bad is None, bad


# Large enough to reach the router through shared memory, so the compressor
# takes it (see test_php_compression.py and issue 162 for small bodies).
BODY = gzip.compress(b'A' * 100000, compresslevel=0)


def post(body, url='/', accept='gzip', timeout=30):
    # The "variables" application echoes the request body with the request's
    # Content-Type.  It needs a Custom-Header to build its response.  Raw
    # socket: the response body must not be decoded.
    sock = socket.create_connection(
        ('127.0.0.1', port_map.port(8080)), timeout
    )
    sock.settimeout(timeout)

    try:
        sock.sendall(
            f'POST {url} HTTP/1.1\r\n'
            f'Host: localhost\r\n'
            f'Content-Type: text/plain\r\n'
            f'Custom-Header: 557\r\n'
            f'Content-Length: {len(body)}\r\n'
            f'Accept-Encoding: {accept}\r\n'
            f'Connection: close\r\n\r\n'.encode()
            + body
        )

        chunks = []
        while True:
            data = sock.recv(256 * 1024)
            if not data:
                break
            chunks.append(data)

    finally:
        sock.close()

    head, _, data = b''.join(chunks).partition(b'\r\n\r\n')
    lines = head.split(b'\r\n')

    headers = {}
    for line in lines[1:]:
        name, _, value = line.partition(b':')
        headers[name.strip().decode()] = value.strip().decode()

    if headers.get('Transfer-Encoding') == 'chunked':
        data = dechunk(data)

    return int(lines[0].split()[1]), headers, data


def configure(response_headers, app='variables'):
    client.load(app)

    action = {"pass": f"applications/{app}"}

    if response_headers is not None:
        action["response_headers"] = response_headers

    assert 'success' in client.conf(
        {
            "http": {
                "compression": {
                    "compressors": [{"encoding": "gzip", "level": 1}]
                }
            }
        },
        'settings',
    ), 'compression'
    assert 'success' in client.conf([{"action": action}], 'routes'), 'routes'
    assert 'success' in client.conf(
        {"*:8080": {"pass": "routes"}}, 'listeners'
    ), 'listeners'


def test_python_compression_control():
    # Without a configured Content-Encoding, the echoed body is compressed.
    # So the test below passes because of the configured field.
    configure(None)

    status, headers, body = post(BODY)

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == 'gzip', 'compressed'
    assert gzip.decompress(body) == BODY, 'gzip of the echoed bytes'


def test_python_compression_response_headers_content_encoding():
    # https://github.com/freeunitorg/freeunit/issues/557, application path.
    # The application sends bytes that are already gzip, and the action
    # names their coding in "response_headers".  The compressor must not
    # code them again: that Content-Encoding replaces the compressor's.
    configure({"Content-Encoding": "gzip"})

    status, headers, body = post(BODY)

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == 'gzip', 'the configured coding'
    assert len(body) == len(BODY), 'the application length'
    assert body == BODY, 'the application bytes, coded once'


def test_python_compression_response_headers_content_encoding_template():
    # A template value that is not safe in a field is never sent.  So it
    # must not keep the compressor out.  Otherwise the body goes out with no
    # Content-Encoding to a client that refused identity.
    configure({"Content-Encoding": "$arg_c"})

    status, headers, body = post(BODY, url='/?c=gzip')

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == 'gzip', 'the configured coding'
    assert body == BODY, 'the application bytes, coded once'

    status, headers, body = post(
        BODY, url='/?c=gzip%0d%0a', accept='gzip, identity;q=0'
    )

    assert status == 200, 'unsafe value: status'
    assert headers.get('Content-Encoding') == 'gzip', 'the compressor coding'
    assert gzip.decompress(body) == BODY, 'gzip of the echoed bytes'


def test_python_compression_app_coding_removed_is_not_coded_again():
    # The application codes its own body and sends its own Content-Encoding.
    # A null Content-Encoding in "response_headers" then removes only the
    # field.  The removal rule is for a coding that Unit would apply, so it
    # does not apply here: the bytes are not coded again, and a client that
    # refused identity gets no 406.
    configure({"Content-Encoding": None}, app='content_encoding')

    for accept in ('gzip', 'gzip, identity;q=0'):
        status, headers, body = post(BODY, accept=accept)

        assert status == 200, f'{accept}: status'
        assert 'Content-Encoding' not in headers, f'{accept}: removed'
        assert body == BODY, f'{accept}: the application bytes'


def test_python_compression_empty_content_length():
    # An application response with "Content-Length: 0" carries the length in
    # the field, not in content_length_n.  Before the fix it was coded: the
    # field was dropped for an empty chunked body with Content-Encoding, and
    # "identity;q=0" was answered with 406.  An empty body has no bytes to
    # code or to refuse.
    configure(None)

    for accept in ('gzip', 'gzip, identity;q=0', 'identity;q=0'):
        status, headers, body = post(b'', accept=accept)

        assert status == 200, f'{accept}: status'
        assert 'Content-Encoding' not in headers, f'{accept}: not coded'
        assert headers.get('Content-Length') == '0', f'{accept}: length kept'
        assert body == b'', f'{accept}: empty body'


@pytest.mark.parametrize('body', ['hello', ''])
@pytest.mark.parametrize('encoding', ENCODINGS)
def test_python_compression_short_body(encoding, body):
    # The application declares "Content-Length: 10" and sends fewer bytes, or
    # none.  No data buffer completes the declared length, so the stream is
    # ended at the last buffer.  Before the fix the coded body ended without
    # the stream's trailer, and a client could not decode it.
    setup_compression(encoding)

    status, headers, coded = fetch(
        1,
        encoding,
        extra={
            'X-Parts': '1',
            'X-Delay': '0',
            'X-Body': body,
            'X-Content-Length': '10',
        },
    )

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == encoding, 'coded'

    coded = dechunk(coded)

    assert coded != b'', 'a coded body is never empty'
    assert decoder(encoding)(coded) == body.encode(), 'complete stream'


@pytest.mark.parametrize('encoding', ENCODINGS)
def test_python_compression_unknown_length(encoding):
    # A streamed response with no Content-Length (#856).  The router used to
    # skip compression for an unknown length, so such a response, and any
    # PHP script that does not send Content-Length, was never compressed.
    # It is coded, sent chunked, and the last buffer ends the stream.
    setup_compression(encoding)

    status, headers, coded = fetch(
        3001, encoding, extra={'X-Content-Length': 'none'}
    )

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == encoding, 'coded'
    assert headers.get('Transfer-Encoding') == 'chunked', 'chunked'
    assert 'Content-Length' not in headers, 'no length'
    assert headers.get('Vary') == 'Accept-Encoding', 'vary'
    assert decoder(encoding)(dechunk(coded)) == expected(3001), 'decodes'


def test_python_compression_unknown_length_identity_refused():
    # With an unknown length, "identity;q=0" used to get the identity body
    # it refused, because negotiation was skipped.  It is negotiated now:
    # an acceptable coding is used, and none at all is a 406.
    setup_compression('gzip')

    status, headers, coded = fetch(
        3003, 'gzip, identity;q=0', extra={'X-Content-Length': 'none'}
    )

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == 'gzip', 'coded'
    assert gzip.decompress(dechunk(coded)) == expected(3003), 'decodes'

    status, _, _ = fetch(
        3004, 'identity;q=0', extra={'X-Content-Length': 'none'}
    )

    assert status == 406, 'nothing acceptable'



def test_python_compression_off_unknown_length():
    # Without "compression", a response of unknown length skips negotiation
    # when no Accept-Encoding field holds a weight.  A refusal of identity
    # carries a weight, so it is still a 406, and the rest is served as is.
    client.load('compression_stream', threads=32)

    for status, accept in (
        (406, 'identity;q=0'),
        (406, 'IDENTITY;Q=0'),
        (406, 'gzip, identity;q=0'),
        (406, '*;q=0'),
        (200, '*;q=0, identity'),
        (200, 'identity;q=0.5'),
        (200, 'gzip, deflate, br, zstd'),
        (200, 'identity'),
        (200, None),
        # The refusal can sit in the second of two Accept-Encoding fields.
        (406, ['gzip', 'identity;q=0']),
    ):
        headers = request_headers(3005, accept or '', 1)
        headers['X-Content-Length'] = 'none'

        if accept is None:
            del headers['Accept-Encoding']

        resp = client.get(
            headers=headers,
            raw_resp=True,
            encoding='latin1',
            read_buffer_size=65536,
        )

        head, _, body = resp.partition('\r\n\r\n')

        assert int(head.split(' ', 2)[1]) == status, f'status, {accept}'

        if status == 200:
            assert 'Content-Encoding' not in head, f'not coded, {accept}'
            assert dechunk(body.encode('latin1')) == expected(
                3005, 1
            ), f'body, {accept}'


@pytest.mark.parametrize('length', ['known', 'none'])
def test_python_compression_unknown_length_206(length):
    # An application's 206 is not coded, whatever its length: its
    # Content-Range counts identity bytes.  "identity;q=0" then has nothing
    # acceptable, so it is a 406.
    setup_compression('gzip')
    extra = {
        'X-Parts': '1',
        'X-Body': '0123456789',
        'X-Content-Length': '10' if length == 'known' else 'none',
        'X-Range': 'bytes 0-9/1000',
    }
    rid = 3005 if length == 'none' else 3008

    status, headers, body = fetch(rid, 'gzip', extra=extra)

    assert status == 206, 'status'
    assert 'Content-Encoding' not in headers, 'not coded'
    assert headers.get('Content-Range') == 'bytes 0-9/1000', 'range'
    if length == 'none':
        body = dechunk(body)
    assert body == b'0123456789', 'identity body'

    # gzip is selected, so the 406 comes from the 206 branch, not from an
    # Accept-Encoding with no acceptable coding at all.
    status, headers, _ = fetch(rid + 1, 'gzip, identity;q=0', extra=extra)

    assert status == 406, 'identity refused'
    assert headers.get('Vary') == 'Accept-Encoding', 'vary'


def test_python_compression_unknown_length_below_min_length():
    # "min_length" applies only to a known length.  A short stream of
    # unknown length is coded.
    setup_compression('gzip')
    assert 'success' in client.conf(
        {
            "http": {
                "compression": {
                    "types": ["text/plain"],
                    "compressors": [{"encoding": "gzip", "min_length": 1000}],
                }
            }
        },
        'settings',
    )

    status, headers, coded = fetch(
        3007,
        'gzip',
        extra={
            'X-Parts': '1',
            'X-Body': '0123456789',
            'X-Content-Length': 'none',
        },
    )

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == 'gzip', 'coded'
    assert gzip.decompress(dechunk(coded)) == b'0123456789', 'decodes'


def brotli_lgwin(coded):
    # The window size the stream header declares (RFC 7932, 9.1).
    first = coded[0]

    if not first & 1:
        return 16

    n = (first >> 1) & 7
    if n:
        return 17 + n

    n = (first >> 4) & 7
    return 10 if n == 1 else 8 + n


BROTLI_BODY = ' '.join(
    'w%d' % ((i * 7919) % 613) for i in range(300)
)


@pytest.mark.parametrize(
    'clen',
    [
        pytest.param('none', id='unknown'),
        pytest.param(str(len(BROTLI_BODY)), id='known'),
    ],
)
def test_python_compression_brotli_window(clen):
    # The window is capped at 19 bits, whatever the length.
    setup_compression('br')
    body = BROTLI_BODY.encode()

    status, headers, coded = fetch(
        1,
        'br',
        extra={'X-Parts': '1', 'X-Body': BROTLI_BODY, 'X-Content-Length': clen},
    )

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == 'br', 'coded'

    coded = dechunk(coded)

    assert brotli_lgwin(coded) <= 19, 'window'
    assert decoder('br')(coded) == body, 'decodes'


@pytest.mark.parametrize(
    'names',
    [
        pytest.param('Accept-Ranges', id='canonical'),
        pytest.param('accept-ranges', id='lower'),
        pytest.param('Accept-Ranges,ACCEPT-RANGES', id='twice'),
    ],
)
def test_python_compression_accept_ranges(names):
    # An application's own Accept-Ranges counts identity bytes, so every
    # such field goes from the coded response, in any letter case.  The
    # identity response keeps them all.
    setup_compression('gzip')
    extra = {
        'X-Parts': '1',
        'X-Body': '0123456789' * 10,
        'X-Accept-Ranges': names,
    }

    def ranges(headers):
        return [k for k in headers if k.lower() == 'accept-ranges']

    status, headers, coded = fetch(3010, 'gzip', extra=extra)

    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == 'gzip', 'coded'
    assert ranges(headers) == [], 'coded: no Accept-Ranges'
    assert gzip.decompress(dechunk(coded)) == b'0123456789' * 10, 'decodes'

    status, headers, body = fetch(3011, 'identity', extra=extra)

    assert status == 200, 'identity status'
    assert 'Content-Encoding' not in headers, 'identity'
    assert sorted(ranges(headers)) == sorted(names.split(',')), 'identity'
    assert body == b'0123456789' * 10, 'identity body'


@pytest.mark.parametrize(
    ('limit', 'length', 'coded'),
    [
        (PARTS * SIZE, str(PARTS * SIZE), True),
        (PARTS * SIZE - 1, str(PARTS * SIZE), False),
        # A response of unknown length has nothing to compare with the limit.
        (1, 'none', True),
    ],
)
def test_python_compression_max_length(limit, length, coded):
    setup_compression('gzip')

    assert 'success' in client.conf(
        str(limit), 'settings/http/compression/compressors/0/max_length'
    ), 'max_length'

    status, headers, body = fetch(
        1, 'gzip', extra={'X-Content-Length': length}
    )

    assert status == 200
    assert headers['Vary'] == 'Accept-Encoding'

    if coded:
        assert headers.get('Content-Encoding') == 'gzip'

        if headers.get('Transfer-Encoding') == 'chunked':
            body = dechunk(body)

        assert gzip.decompress(body) == expected(1)

    else:
        assert 'Content-Encoding' not in headers
        assert headers['Content-Length'] == length
        assert body == expected(1)
