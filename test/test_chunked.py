import re
import socket
import sys
import time

import pytest
from conftest import pid_by_name
from unit.applications.lang.python import ApplicationPython
from unit import port as port_map

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()


@pytest.fixture(autouse=True)
def setup_method_fixture():
    client.load('mirror')

    assert 'success' in client.conf(
        {"http": {"chunked_transform": True}}, 'settings'
    )


def send_split(cases, pause):
    """Send each case, a list of writes, on a connection of its own.

    A pause before each write puts it in its own read of the router.  The
    cases run side by side and share the pauses.  Returns what each
    connection got until the server closed it, so every case must make the
    server close: a connection left open fails with a socket timeout.
    """

    socks = []

    try:
        for _ in cases:
            sock = socket.create_connection(('127.0.0.1', port_map.port(8080)))
            socks.append(sock)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            sock.settimeout(15)

        for i in range(max(len(writes) for writes in cases)):
            if i > 0:
                time.sleep(pause)

            for sock, writes in zip(socks, cases):
                if i < len(writes):
                    try:
                        sock.sendall(writes[i])
                    except OSError:
                        # The router closed it: the response tells the reason.
                        pass

        resps = []

        for sock in socks:
            resp = bytearray()

            while part := sock.recv(4096):
                resp += part

            resps.append(bytes(resp))

        return resps

    finally:
        for sock in socks:
            sock.close()


def test_chunked():
    def chunks(chunks=[]):
        body = ''

        for c in chunks:
            body = f'{body}{len(c):x}\r\n{c}\r\n'

        resp = client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Transfer-Encoding': 'chunked',
            },
            body=f'{body}0\r\n\r\n',
        )

        expect_body = ''.join(chunks)

        assert resp['status'] == 200
        assert resp['headers']['Content-Length'] == str(len(expect_body))
        assert resp['body'] == expect_body

    chunks()
    chunks(['1'])
    chunks(['0123456789'])
    chunks(['0123456789' * 128])
    chunks(['0123456789' * 512])
    chunks(['0123456789' * 128, '1', '1', '0123456789' * 128, '1'])


def test_chunked_pipeline():
    sock = client.get(
        no_recv=True,
        headers={
            'Host': 'localhost',
            'Transfer-Encoding': 'chunked',
        },
        connection_close=False,
        body='1\r\n$\r\n0\r\n\r\n',
    )

    resp = client.get(
        sock=sock,
        headers={
            'Host': 'localhost',
            'Transfer-Encoding': 'chunked',
            'Connection': 'close',
        },
        body='1\r\n%\r\n0\r\n\r\n',
        raw_resp=True,
    )

    assert len(re.findall('200 OK', resp)) == 2
    assert len(re.findall('Content-Length: 1', resp)) == 2
    assert len(re.findall('$', resp)) == 1
    assert len(re.findall('%', resp)) == 1

    continue_resp = b'HTTP/1.1 100 Continue\r\n\r\n'

    def read_continue(sock):
        data = b''
        sock.settimeout(5)

        while len(data) < len(continue_resp):
            part = sock.recv(len(continue_resp) - len(data))
            if not part:
                break

            data += part

        assert data == continue_resp

    # Pipelined request arriving in the same body read after "0\r\n\r\n".
    sock = client.http(
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Expect: 100-continue\r\n'
        b'Transfer-Encoding: chunked\r\n\r\n',
        raw=True,
        no_recv=True,
    )
    read_continue(sock)
    sock.sendall(
        b'1\r\n$\r\n0\r\n\r\n'
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n'
        b'1\r\n%\r\n0\r\n\r\n'
    )
    resp = client.recvall(sock, read_timeout=5).decode()
    sock.close()

    assert len(re.findall('200 OK', resp)) == 2
    assert len(re.findall('Content-Length: 1', resp)) == 2
    assert len(re.findall(r'\$', resp)) == 1
    assert len(re.findall('%', resp)) == 1

    # S2: Content-Length larger than body_buffer_size (16 KiB) with a
    # pipelined second request arriving in the final body read.
    sock = client.http(
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Expect: 100-continue\r\n'
        b'Content-Length: 17000\r\n\r\n',
        raw=True,
        no_recv=True,
    )
    read_continue(sock)
    sock.sendall(
        b'a' * 17000
        + b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Content-Length: 1\r\nConnection: close\r\n\r\n%'
    )
    resp = client.recvall(sock, read_timeout=5).decode()
    sock.close()

    assert len(re.findall('200 OK', resp)) == 2
    assert len(re.findall('Content-Length: 17000', resp)) == 1
    assert len(re.findall('Content-Length: 1\r\n', resp)) == 1
    assert 'a' * 17000 in resp
    assert resp.endswith('\r\n\r\n%')

    # S3: Chunked file-backed body split across CHUNK_MIDDLE in the first
    # read ("1000\r\nabc") and the remaining 4093 chunk bytes + "0\r\n\r\n"
    # + pipelined request in the second read.
    sock = client.http(
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Expect: 100-continue\r\n'
        b'Transfer-Encoding: chunked\r\n\r\n'
        b'1000\r\nabc',
        raw=True,
        no_recv=True,
    )
    read_continue(sock)
    sock.sendall(
        b'a' * 4093
        + b'\r\n0\r\n\r\n'
        + b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Content-Length: 1\r\nConnection: close\r\n\r\n%'
    )
    resp = client.recvall(sock, read_timeout=5).decode()
    sock.close()

    assert len(re.findall('200 OK', resp)) == 2
    assert len(re.findall('Content-Length: 4096', resp)) == 1
    assert len(re.findall('Content-Length: 1\r\n', resp)) == 1
    assert 'abc' + 'a' * 4093 in resp
    assert resp.endswith('\r\n\r\n%')


def test_chunked_max_body_size():
    assert 'success' in client.conf(
        {'max_body_size': 1024, 'chunked_transform': True}, 'settings/http'
    )

    body = f'{2048:x}\r\n{"x" * 2048}\r\n0\r\n\r\n'

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Transfer-Encoding': 'chunked',
            },
            body=body,
        )['status']
        == 413
    )


def test_chunked_max_body_size_later_read():
    # The body crosses the limit in a read after the header read.  That
    # check closed the connection with no status line.
    # https://github.com/freeunitorg/freeunit/issues/542
    assert 'success' in client.conf(
        {'max_body_size': 8, 'chunked_transform': True}, 'settings/http'
    )

    head = (
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Transfer-Encoding: chunked\r\n'
    )

    # Each write ends with the CRLF after the chunk data, and goes in its own
    # read.
    over, control = send_split(
        [
            [head + b'\r\n', b'5\r\nhello\r\n', b'6\r\nworld!\r\n'],
            [
                head + b'Connection: close\r\n\r\n',
                b'5\r\nhello\r\n',
                b'3\r\nabc\r\n',
                b'0\r\n\r\n',
            ],
        ],
        0.3,
    )

    # The request does not ask to close, so "Connection: close" in the
    # response shows that keep-alive was turned off.  The rest of the body
    # is never read.
    assert over.startswith(b'HTTP/1.1 413 '), over
    assert b'\r\nConnection: close\r\n' in over, over

    # Control: exactly 8 bytes is not over the limit.
    assert control.startswith(b'HTTP/1.1 200 '), control
    assert control.endswith(b'\r\n\r\nhelloabc'), control


def test_chunked_malformed_later_read():
    # A malformed chunk in a read after the header read got 400, but the
    # connection stayed open for a next request.
    sock = client.http(
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Transfer-Encoding: chunked\r\n\r\n',
        raw=True,
        no_recv=True,
    )

    # "X" stands where the CRLF after the chunk data must be.
    time.sleep(0.3)
    sock.sendall(b'5\r\nhelloXXXXXXXX')

    start = time.monotonic()
    resp = client.recvall(sock, read_timeout=5)
    elapsed = time.monotonic() - start
    sock.close()

    assert resp.startswith(b'HTTP/1.1 400 '), resp
    assert b'\r\nConnection: close\r\n' in resp, resp

    # The server closes the connection.  recvall() returns at the end of
    # the stream, not at its read timeout.
    assert elapsed < 3, elapsed


def test_chunked_read_ends_after_chunk_data():
    # A read that ended right after the chunk data, before its CRLF, left
    # that data in the read buffer.  The next read was parsed after it, so
    # the parser found "h" where the CRLF must be, and the request got 400.
    # https://github.com/freeunitorg/freeunit/issues/543
    head = (
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n'
    )

    cases = [
        # The read after the header read ends after the chunk data.
        ([head, b'5\r\nhello', b'\r\n0\r\n\r\n'], b'hello'),
        # The same, with a second chunk after the CRLF.
        (
            [head, b'5\r\nhello', b'\r\n6\r\nworld!', b'\r\n0\r\n\r\n'],
            b'helloworld!',
        ),
        # The header read itself ends after the chunk data.
        ([head + b'5\r\nhello', b'\r\n0\r\n\r\n'], b'hello'),
        # Controls: the read ends inside the data, or after its CRLF.
        ([head, b'5\r\nhel', b'lo\r\n0\r\n\r\n'], b'hello'),
        ([head, b'5\r\nhello\r\n', b'0\r\n\r\n'], b'hello'),
    ]

    resps = send_split([writes for writes, _ in cases], 0.3)

    for (writes, expect_body), resp in zip(cases, resps):
        assert resp.startswith(b'HTTP/1.1 200 '), (writes, resp)
        assert resp.endswith(b'\r\n\r\n' + expect_body), (writes, resp)


def test_chunked_after_last():
    resp = client.get(
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Transfer-Encoding': 'chunked',
        },
        body='1\r\na\r\n0\r\n\r\n1\r\nb\r\n0\r\n\r\n',
    )

    assert resp['status'] == 200
    assert resp['headers']['Content-Length'] == '1'
    assert resp['body'] == 'a'


def test_chunked_trailer():
    def check(trailer_part):
        resp = client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Transfer-Encoding': 'chunked',
            },
            body=f'5\r\nhello\r\n0\r\n{trailer_part}\r\n',
        )

        assert resp['status'] == 200
        assert resp['headers']['Content-Length'] == '5'
        assert resp['body'] == 'hello'

    check('X-Trailer-Test: trailed\r\n')
    check('A: 1\r\nB: 2\r\n')
    check('X-T:v\r\n')
    check('X-T:\r\n')

    def check_invalid(trailer_part, reason):
        resp = client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Transfer-Encoding': 'chunked',
            },
            body=f'5\r\nhello\r\n0\r\n{trailer_part}\r\n',
        )

        assert resp['status'] == 400, reason

    # A trailer line must be a field line.  The colonless case is the one that
    # matters: a peer that ends the message at the terminal CRLF reads those
    # bytes as the start of the next request, so accepting them here would let
    # a request be smuggled past whichever side is more lenient.
    check_invalid('GET /admin HTTP/1.1\r\n', 'colonless request line')
    check_invalid('X-T\r\n', 'field-name with no colon')
    check_invalid(': v\r\n', 'empty field-name')
    check_invalid('X-T : v\r\n', 'space before colon')
    check_invalid(' X-T: v\r\n', 'obs-fold continuation')

    # An oversized trailer section is rejected (parser cap is 4096 bytes).
    # Just over the cap rather than far over it: the counter is cumulative
    # across reads, so either works, but this keeps the case from depending on
    # how much of the body lands in the first read.
    check_invalid(f'X: {"a" * 4200}\r\n', 'oversized trailer')


def test_chunked_extension():
    # RFC 9112, 7.1.1: chunk-ext = *( BWS ";" BWS chunk-ext-name
    # [ BWS "=" BWS chunk-ext-val ] ).  A valid extension is ignored.  Any
    # other bytes before the CRLF were skipped, so a peer that frames the
    # body another way could disagree with Unit about where it ends.
    # https://github.com/freeunitorg/freeunit/issues/916
    head = (
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n'
    )

    rest = b'hello\r\n0\r\n\r\n'

    def post(*writes):
        # Each write after the first goes in its own read.  The short read
        # timeout ends the wait for a request that hangs: the response is
        # then empty and has no status.
        sock = client.http(head + writes[0], raw=True, no_recv=True)

        for w in writes[1:]:
            time.sleep(0.2)
            sock.sendall(w)

        resp = client.recvall(sock, read_timeout=5).decode()
        sock.close()

        return client._resp_to_dict(resp)

    for size_line in [
        b'5;a\r\n',
        b'5;a=b\r\n',
        b'5;a=b;c;d=e\r\n',
        b'5 ;a\r\n',
        b'5\t;a=b\r\n',
        b'5; a = b ;\tc\r\n',
        b'5;a=""\r\n',
        b'5;a="b \\"c\\" ;d=e"\r\n',
        b'5;a="\\\\";b=c\r\n',
    ]:
        resp = post(size_line + rest)

        assert resp.get('status') == 200, size_line
        assert resp['body'] == 'hello', size_line

    # The extension split across reads.
    resp = post(b'5;a="b', b' c";d', b'=e\r\n' + rest)
    assert resp.get('status') == 200, 'split extension'
    assert resp['body'] == 'hello', 'split extension'

    accepted = []

    for size_line, reason in [
        # The rows of the issue.
        (b'5;\r\n', 'bare ";"'),
        (b'5;bad[=x\r\n', 'non-token name'),
        (b'5;\0ext\r\n', 'NUL'),
        (b'5;\n', 'bare LF'),
        # More of the grammar.
        (b'5;a\rb\r\n', 'bare CR'),
        (b'5;a\n\r\n', 'bare LF after the name'),
        (b'5;a;\r\n', 'trailing ";"'),
        (b'5;=b\r\n', 'empty name'),
        (b'5;a=\r\n', 'empty value'),
        (b'5;a=b c\r\n', 'space in the value'),
        (b'5;a \r\n', 'space before the CRLF'),
        (b'5 \r\n', 'space after the size, no extension'),
        (b'5;a="b\r\n', 'unterminated quoted-string'),
        (b'5;a="b\0"\r\n', 'NUL in a quoted-string'),
    ]:
        status = post(size_line + rest).get('status')

        if status != 400:
            accepted.append((reason, status))

    resp = post(b'5;a="b', b'\0"\r\n' + rest)

    if resp.get('status') != 400:
        accepted.append(('split extension with NUL', resp.get('status')))

    # All of them in one assert, to see every row that is not refused.
    # A status of None is no response within the read timeout.
    assert not accepted, accepted


def test_chunked_transform():
    assert 'success' in client.conf(
        [
            {
                "match": {"headers": {"Content-Length": "5"}},
                "action": {
                    "return": 200,
                    "response_headers": {"X-CL": "$header_content_length"},
                },
            }
        ],
        'routes',
    )
    assert 'success' in client.conf(
        {"*:8080": {"pass": "routes"}}, 'listeners'
    )

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Transfer-Encoding': 'chunked',
        },
        body='5\r\nhello\r\n0\r\n\r\n',
    )
    assert resp['status'] == 200
    assert resp['headers']['X-CL'] == '5'

    assert 'success' in client.conf(
        {"http": {"chunked_transform": False}}, 'settings'
    )

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Transfer-Encoding': 'chunked',
            },
            body='0\r\n\r\n',
        )['status']
        == 411
    )

    assert 'success' in client.conf(
        {"*:8080": {"pass": "applications/mirror"}}, 'listeners'
    )


def _proc_field(path, name):
    try:
        with open(path, encoding='utf-8') as f:
            for line in f:
                if line.startswith(name + ':'):
                    return int(line.split()[1])
    except (OSError, ValueError):
        return None

    return None


@pytest.mark.skipif(
    sys.platform != 'linux',
    reason='reads the router /proc/<pid>/status and /proc/<pid>/io',
)
def test_chunked_body_memory():
    # Each decoded chunk is one buffer from the request memory pool.  The
    # router frees the buffers as it writes them, one writev() per parsed
    # read buffer, so it holds a bounded number of them and makes one write
    # per read, not one per chunk.  Reads the router's peak RSS and write
    # syscall count from /proc.
    assert 'success' in client.conf([{"action": {"return": 200}}], 'routes')
    assert 'success' in client.conf(
        {"*:8080": {"pass": "routes"}}, 'listeners'
    )

    router = pid_by_name('unit: router')
    assert router is not None, 'router pid'

    status = f'/proc/{router}/status'
    io = f'/proc/{router}/io'

    hwm0 = _proc_field(status, 'VmHWM')
    syscw0 = _proc_field(io, 'syscw')
    vmpeak = _proc_field(status, 'VmPeak')

    if hwm0 is None or syscw0 is None:
        pytest.skip('router /proc/<pid>/{status,io} is unreadable')

    # n is large enough that one held buffer per chunk would raise the
    # router's peak RSS above the heap high-water mark that an earlier test
    # in the same unitd leaves (glibc keeps freed pages resident), so the
    # RSS bound can fail in a shared unitd too.  The decoded body, n bytes,
    # is under the default max_body_size, so this is not a 413.
    n = 1000000
    body = b'1\r\nx\r\n' * n + b'0\r\n\r\n'

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Transfer-Encoding': 'chunked',
        },
        body=body,
    )
    assert resp['status'] == 200

    hwm1 = _proc_field(status, 'VmHWM')
    syscw1 = _proc_field(io, 'syscw')

    assert hwm1 is not None and syscw1 is not None

    # The write bound is relative to n.  One writev() per read buffer is a
    # few hundred writes for this body on a release build (382 measured),
    # and about n/8 on a debug build, where the debug log lines of the
    # memory pool's malloc, free and posix_memalign calls are writes too
    # (116,242 measured).  One write per chunk would be at least n.
    syscalls = syscw1 - syscw0

    assert syscalls < n // 2, f'{syscalls} write syscalls for {n} chunks'

    # The RSS bound runs only on an uninstrumented build.  AddressSanitizer
    # reserves a shadow of terabytes (VmPeak) and grows RSS for this
    # workload however the slices are handled; the write bound above still
    # holds under it.
    if vmpeak is not None and vmpeak < 100 * 1024 * 1024:
        peak_growth = hwm1 - hwm0

        assert peak_growth < 10000, (
            f'router peak RSS grew {peak_growth} kB for {n} chunks'
        )


def test_chunked_many_chunks_body():
    # More chunks in a read than one writev() takes.  The router moves the
    # slices beyond the first ones down in the read buffer and writes them
    # with one call, so a wrong move shows in the body that the application
    # gets back.  The chunks have 1 to 13 bytes, so the size lines use the
    # hex digits 1 to 9 and a to d, and the reads cut the chunks at
    # different places.
    chunks = []

    for i in range(20000):
        chunks.append(
            ''.join(chr(97 + (i + j) % 26) for j in range(1 + i % 13))
        )

    body = ''.join(f'{len(c):x}\r\n{c}\r\n' for c in chunks) + '0\r\n\r\n'

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Transfer-Encoding': 'chunked',
        },
        body=body,
    )

    expect_body = ''.join(chunks)

    assert resp['status'] == 200, 'status'
    assert resp['headers']['Content-Length'] == str(len(expect_body)), 'length'
    assert resp['body'] == expect_body, 'body'


def test_chunked_invalid():
    # invalid chunkes

    def check_body(body):
        assert (
            client.get(
                headers={
                    'Host': 'localhost',
                    'Connection': 'close',
                    'Transfer-Encoding': 'chunked',
                },
                body=body,
            )['status']
            == 400
        )

    check_body('1\r\nblah\r\n0\r\n\r\n')
    check_body('1\r\n\r\n1\r\n0\r\n\r\n')
    check_body('1\r\n1\r\n\r\n0\r\n\r\n')

    # Non-hex chunk size.
    check_body('z\r\nX\r\n0\r\n\r\n')

    # Chunk size that overflows the size accumulator must be rejected,
    # not silently wrapped (guards nxt_size_is_sufficient in the chunk
    # parser).  17 hex digits overshoot a 64-bit accumulator.
    check_body('1' + 'f' * 16 + '\r\nX\r\n0\r\n\r\n')

    # invalid transfer encoding header

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Transfer-Encoding': ['chunked', 'chunked'],
            },
            body='0\r\n\r\n',
        )['status']
        == 400
    ), 'two Transfer-Encoding headers'

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Transfer-Encoding': 'chunked',
                'Content-Length': '5',
            },
            body='0\r\n\r\n',
        )['status']
        == 400
    ), 'Transfer-Encoding and Content-Length'

    assert (
        client.get(
            http_10=True,
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Transfer-Encoding': 'chunked',
            },
            body='0\r\n\r\n',
        )['status']
        == 400
    ), 'Transfer-Encoding HTTP/1.0'


def test_chunked_coding_case():
    # RFC 9112, 7: transfer coding names are case-insensitive.
    def post(fields):
        return client.http(
            b'POST / HTTP/1.1\r\nHost: localhost\r\n'
            + fields
            + b'Connection: close\r\n\r\n5\r\nhello\r\n0\r\n\r\n',
            raw=True,
        )

    for coding in [b'chunked', b'Chunked', b'CHUNKED', b'cHuNkEd']:
        resp = post(b'Transfer-Encoding: ' + coding + b'\r\n')

        assert resp['status'] == 200, coding
        assert resp['body'] == 'hello', coding

    # "chunked" twice, or with Content-Length, is a bad request in any
    # letter case.
    resp = post(
        b'Transfer-Encoding: Chunked\r\nTransfer-Encoding: chunked\r\n'
    )
    assert resp['status'] == 400, 'two Transfer-Encoding lines'

    resp = post(b'Transfer-Encoding: CHUNKED\r\nContent-Length: 5\r\n')
    assert resp['status'] == 400, 'Transfer-Encoding and Content-Length'

    # The value must be one "chunked": a list is not supported, also when
    # its other element is empty.
    for coding in [b'chunked,', b'Chunked, ', b'gzip, chunked']:
        resp = post(b'Transfer-Encoding: ' + coding + b'\r\n')

        assert resp['status'] == 501, coding


def test_chunked_split_reads():
    # Each write is delivered to the router as its own read, so it parses
    # buffers that carry only framing bytes -- a chunk-size line, a terminal
    # section -- and produce no body slice.  Such a buffer used to be handed
    # back to its completion handler, which frees it, while the connection kept
    # reading into it: a use-after-free that killed the router (visible as a
    # dropped connection here, and as a heap-use-after-free on the sanitize
    # leg).  freeunitorg/freeunit#148 review.
    req_head = (
        b'POST / HTTP/1.1\r\nHost: localhost\r\n'
        b'Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n'
    )

    cases = [
        # Chunk-size line alone, then data, then the terminal section.
        ([req_head, b'5\r\n', b'hello\r\n', b'0\r\n\r\n'], b'hello'),
        # Several framing-only reads in a row, across two chunks.
        (
            [
                req_head,
                b'4\r\n',
                b'abcd\r\n',
                b'3\r\n',
                b'xyz\r\n',
                b'0\r\n\r\n',
            ],
            b'abcdxyz',
        ),
        # Terminal section split from the body.
        ([req_head, b'5\r\nhello\r\n', b'0\r\n', b'\r\n'], b'hello'),
        # The headers and the chunk-size line in one read, the data later.
        # Here the framing-only buffer is the *header* buffer, which stays
        # linked in h1p->buffers with the parsed fields pointing into it, so
        # recycling it crashed at request close (double completion) rather
        # than on the next read.
        ([req_head + b'5\r\n', b'hello\r\n', b'0\r\n\r\n'], b'hello'),
        # Control: an empty chunked body complete in the first read.  A
        # complete terminal section returns from inside the parse loop, so
        # this shape never reaches the recycle -- it is here to keep it that
        # way if that early return is ever refactored.
        ([req_head + b'0\r\n\r\n'], b''),
        # Trailer-shaped variants of the same boundary, reachable only now
        # that the terminal section is parsed instead of erroring at its
        # first byte: the first read ends inside a trailer field line, so the
        # header buffer is framing-only and the trailer section's final CRLF
        # arrives later.
        ([req_head + b'5\r\nhello\r\n0\r\nX-T: v', b'\r\n\r\n'], b'hello'),
        ([req_head + b'0\r\n', b'X-T: v\r\n', b'\r\n'], b''),
    ]

    # A short pause keeps each write in its own segment; without it the
    # kernel may coalesce them into a single read and the framing-only buffer
    # never occurs.
    resps = send_split([writes for writes, _ in cases], 0.2)

    for (writes, expect_body), resp in zip(cases, resps):
        assert resp != b'', f'router dropped the connection: {writes}'

        head, _, body = resp.partition(b'\r\n\r\n')
        assert head.split(b'\r\n')[0].split()[1] == b'200', f'status: {writes}'
        assert expect_body in body, f'body: {writes}'
