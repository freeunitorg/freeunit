import gzip
import os
import random
import subprocess
import time
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

from unit.applications.proto import ApplicationProto
from unit.compression import brotli_decompress, zstd_decompress

client = ApplicationProto()


@pytest.fixture(autouse=True)
def setup_method_fixture(temp_dir):
    assets_dir = f'{temp_dir}/assets'
    Path(assets_dir).mkdir(parents=True, exist_ok=True)
    Path(f'{assets_dir}/big.css').write_text(
        'body{color:red}' * 500, encoding='utf-8'
    )
    Path(f'{assets_dir}/tiny.css').write_text('ok', encoding='utf-8')
    # Above the 10-byte "min_length" below.  So a 406 on this file can come
    # only from the media type, never from the length.
    Path(f'{assets_dir}/raw').write_text('raw' * 10, encoding='utf-8')

    assert 'success' in client.conf(
        {
            "settings": {
                "http": {
                    "compression": {
                        "types": ["text/css"],
                        "compressors": [
                            {"encoding": "gzip", "level": 5, "min_length": 10}
                        ],
                    }
                }
            },
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"share": f'{assets_dir}$uri'}}],
        }
    ), 'compression configure'


def test_static_compression_baseline():
    resp = client.get(
        url='/big.css',
        headers={
            'Host': 'localhost',
            'Accept-Encoding': 'gzip',
            'Connection': 'close',
        },
    )
    assert resp['status'] == 200, 'compressed 200'
    assert resp['headers']['Content-Encoding'] == 'gzip', 'gzip applied'


@pytest.mark.parametrize('configured', [False, True])
def test_static_compression_no_accept_ranges(temp_dir, configured):
    # A coded response is never served in ranges, so it does not advertise
    # them, even when "response_headers" adds the field after the coding.
    # The identity response does, and a Range still gets a 206 of the
    # identity bytes.
    if configured:
        assert 'success' in client.conf(
            {
                "share": f'{temp_dir}/assets$uri',
                "response_headers": {"Accept-Ranges": "bytes"},
            },
            'routes/0/action',
        ), 'configure'

    def get(**headers):
        return client.get(
            url='/big.css',
            headers={'Host': 'localhost', 'Connection': 'close', **headers},
        )

    coded = get(**{'Accept-Encoding': 'gzip'})
    assert coded['status'] == 200, 'coded status'
    assert coded['headers']['Content-Encoding'] == 'gzip', 'coded'
    assert 'Accept-Ranges' not in coded['headers'], 'coded: no Accept-Ranges'

    plain = get()
    assert plain['status'] == 200, 'identity status'
    assert 'Content-Encoding' not in plain['headers'], 'identity'
    assert plain['headers']['Accept-Ranges'] == 'bytes', 'identity: ranges'

    part = get(**{'Accept-Encoding': 'gzip', 'Range': 'bytes=0-3'})
    assert part['status'] == 206, 'range status'
    assert 'Content-Encoding' not in part['headers'], 'range not coded'
    assert part['headers']['Accept-Ranges'] == 'bytes', 'range: ranges'
    assert part['body'] == 'body', 'range body'


def test_static_compression_regex_match_limit(
    require, temp_dir, wait_for_record
):
    # A "types" regex that reaches its match limit is not a match.  So the
    # response is not compressed.
    require({'modules': {'regex': True}})

    assets_dir = f'{temp_dir}/assets'
    Path(f'{assets_dir}/a.slow').write_text('slow' * 10, encoding='utf-8')
    Path(f'{assets_dir}/a.fast').write_text('fast' * 10, encoding='utf-8')

    assert 'success' in client.conf(
        {
            "static": {
                "mime_types": {',' * 2000: ".slow", "a,bx": ".fast"}
            },
            "compression": {
                "types": ["~^(.*),(.*)[xy]$"],
                "compressors": [
                    {"encoding": "gzip", "level": 5, "min_length": 10}
                ],
            },
        },
        'settings/http',
    ), 'regex types configure'

    headers = {
        'Host': 'localhost',
        'Accept-Encoding': 'gzip',
        'Connection': 'close',
    }

    resp = client.get(url='/a.fast', headers=headers)
    assert resp['status'] == 200, 'fast status'
    assert resp['headers'].get('Content-Encoding') == 'gzip', 'fast gzip'

    # gzip is selected, but the "types" regex reaches its match limit, and
    # that is not a match.  So a client that refuses identity gets a 406,
    # not the bytes that it refused.
    resp = client.get(
        url='/a.slow',
        headers={
            'Host': 'localhost',
            'Accept-Encoding': 'gzip, identity;q=0',
            'Connection': 'close',
        },
    )
    assert resp['status'] == 406, 'slow identity refused'

    resp = client.get(url='/a.slow', headers=headers)
    assert resp['status'] == 200, 'slow status'
    assert 'Content-Encoding' not in resp['headers'], 'slow identity'
    assert resp['body'] == 'slow' * 10, 'slow body'

    assert (
        wait_for_record(r'\[warn\].+reached the match limit on 2000 bytes')
        is not None
    ), 'match limit log'


def test_static_compression_removed_between_requests():
    # #167: the compression state used to be process-global and allocated
    # from the router configuration that parsed it, so a configuration
    # without a "compression" block left it pointing into a freed pool and
    # the next request killed the router.  Pin the transition itself: every
    # other test in this file only ever configures compression, so the bug
    # reproduced through the file order of a whole suite run rather than
    # through any one file.
    headers = {
        'Host': 'localhost',
        'Accept-Encoding': 'gzip',
        'Connection': 'close',
    }

    resp = client.get(url='/big.css', headers=headers)
    assert resp['headers']['Content-Encoding'] == 'gzip', 'gzip before'

    assert 'success' in client.conf_delete(
        'settings/http/compression'
    ), 'compression removed'

    resp = client.get(url='/big.css', headers=headers)
    assert resp['status'] == 200, 'identity after the block is removed'
    assert 'Content-Encoding' not in resp['headers'], 'no coding after'

    # The second request is the one that used to find a freed pool: the
    # first may be answered before the old configuration is released.
    resp = client.get(url='/big.css', headers=headers)
    assert resp['status'] == 200, 'router still serving'


def test_static_compression_precondition_does_not_mask_406():
    # RFC 9110 Sect. 13.2.1: an ordinary failure outranks a precondition.  A
    # client that refuses every encoding cannot be served at all, so the
    # answer is 406 -- a validator must not turn that into 304 or 412.
    etag = client.get(url='/big.css')['headers']['ETag']

    def get(**headers):
        return client.get(
            url='/big.css',
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Accept-Encoding': 'identity;q=0, *;q=0',
                **headers,
            },
        )

    assert get()['status'] == 406, 'unacceptable without a validator'
    assert get(**{'If-None-Match': '*'})['status'] == 406, '406 outranks 304'
    assert get(**{'If-None-Match': etag})['status'] == 406, '406 over 304'
    assert get(**{'If-Match': '"nope"'})['status'] == 406, '406 outranks 412'


def test_static_compression_304_carries_no_encoding():
    # A 304 sends no body, so it must not claim one is encoded, and the
    # compressor must not have been initialised for it either.
    etag = client.get(url='/big.css')['headers']['ETag']

    resp = client.get(
        url='/big.css',
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Accept-Encoding': 'gzip',
            'If-None-Match': etag,
        },
    )

    assert resp['status'] == 304, 'not modified'
    assert resp['body'] == '', 'no body'
    assert 'Content-Encoding' not in resp['headers'], 'no Content-Encoding'
    assert 'Content-Length' not in resp['headers'], 'no Content-Length'


def test_static_compression_vary():
    # RFC 9110 Sect. 12.5.5: a response subject to proactive negotiation must
    # say what it varied on, or a shared cache may serve gzip bytes to a
    # client that cannot decode them.  This is the companion of the weak
    # entity-tag: that makes revalidation distinguish the codings, this makes
    # the cache key distinguish them.
    def get(**headers):
        return client.get(
            url='/big.css',
            headers={'Host': 'localhost', 'Connection': 'close', **headers},
        )

    resp = get(**{'Accept-Encoding': 'gzip'})
    assert resp['status'] == 200
    assert resp['headers']['Content-Encoding'] == 'gzip', 'compressed'
    assert (
        resp['headers']['Vary'] == 'Accept-Encoding'
    ), 'Vary on the coded response'

    # The identity response is the one a cache must not reuse for a
    # gzip-capable client, so it needs the header just as much.
    resp = get()
    assert resp['status'] == 200
    assert 'Content-Encoding' not in resp['headers'], 'not compressed'
    assert (
        resp['headers']['Vary'] == 'Accept-Encoding'
    ), 'Vary on the identity response too'


VARY_MERGE = [
    # An empty value has no tokens to append to, so it is replaced
    # rather than appended to -- otherwise ", Accept-Encoding".
    ('', 'Accept-Encoding'),
    # A different header still needs the coding added: the response
    # varies on both.  An operator writing "Origin" is adding CORS and
    # is almost never aware Unit generates the field at all.
    ('Origin', 'Origin, Accept-Encoding'),
    ('a, b, c', 'a, b, c, Accept-Encoding'),
    # Already named: left exactly as written, and compared per token so
    # that "X-Accept-Encoding" does not count as a match.
    ('Accept-Encoding', 'Accept-Encoding'),
    ('a, Accept-Encoding', 'a, Accept-Encoding'),
    ('X-Accept-Encoding', 'X-Accept-Encoding, Accept-Encoding'),
    # The token scan compares case-insensitively, as a field name must
    # be.  With nxt_strncasecmp() swapped for nxt_strncmp() every other
    # case here still passes; this one appends and fails.
    ('accept-encoding', 'accept-encoding'),
    ('a, ACCEPT-ENCODING', 'a, ACCEPT-ENCODING'),
    # "*" varies on everything already; adding to it would say less.
    ('*', '*'),
    # A trailing separator is appended after the last real token, not
    # after the comma: "Origin,," is legal but pointless.
    ('Origin,', 'Origin, Accept-Encoding'),
    ('Origin, ', 'Origin, Accept-Encoding'),
    # Optional whitespace is trimmed before the comparisons, and the
    # value itself is left alone.  "response_headers" is the one source
    # measured to deliver an untrimmed value: it passes the configured
    # string through verbatim, where PHP normalises trailing whitespace
    # before libunit sees it.  Whether any other language module also
    # delivers one is untested, so treat the trim's wider rationale as
    # unverified and this case as the reason it stays.
    #
    # Without the trim around the wildcard test, "* " appends and emits
    # "*, Accept-Encoding", narrowing a header that varied on
    # everything.  The last case is trimmed per token instead, by the
    # "already listed?" scan.
    #
    # The leading-space case also depends on the test client preserving
    # leading OWS in a field value, which some parsers strip; it is
    # asserting Unit's behaviour through a client that happens not to.
    ('* ', '* '),
    (' * ', ' * '),
    ('Accept-Encoding ', 'Accept-Encoding '),
]


def test_static_compression_vary_merge(temp_dir):
    # "response_headers" runs after the field is generated and replaces or
    # removes a field it names outright.  A response chosen by negotiation
    # varies on Accept-Encoding whatever an operator wrote there, so the
    # merge is re-asserted afterwards; without that, a "Vary: Origin" in the
    # configuration silently drops the coding from every shared cache key.
    # test_static_compression_vary() has the case with no "Vary" configured.
    for configured, expected in VARY_MERGE:
        assert 'success' in client.conf(
            {
                "share": f'{temp_dir}/assets$uri',
                "response_headers": {"Vary": configured},
            },
            'routes/0/action',
        ), f'configure {configured!r}'

        resp = client.get(
            url='/big.css',
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Accept-Encoding': 'gzip',
            },
        )

        assert resp['status'] == 200, f'status 200: {configured!r}'
        assert (
            resp['headers']['Content-Encoding'] == 'gzip'
        ), f'compressed: {configured!r}'
        assert (
            resp['headers']['Vary'] == expected
        ), f'merged Vary: {configured!r}'


def test_static_compression_vary_merge_removed(temp_dir):
    # "response_headers" can remove a field outright by setting it to null,
    # and removal is f->skip = 1 rather than an erasure.  The merge scan
    # filters on !f->skip, so a removed Vary is invisible to it: "vary" stays
    # NULL and control reaches the tail that adds a fresh field.  The response
    # therefore holds two Vary fields, one skipped and one new.
    #
    # Assert the emitted header is a single string, not a list.  The test
    # client collapses one occurrence to a str and two to a list, so this
    # fails if the skipped field is ever serialised -- a class of bug this
    # code has hit before, where a skipped response field's slot is reused.
    assert 'success' in client.conf(
        {
            "share": f'{temp_dir}/assets$uri',
            "response_headers": {"Vary": None},
        },
        'routes/0/action',
    ), 'configure'

    for coding in ({'Accept-Encoding': 'gzip'}, {}):
        resp = client.get(
            url='/big.css',
            headers={'Host': 'localhost', 'Connection': 'close', **coding},
        )

        assert resp['status'] == 200, f'status 200: {coding}'
        assert (
            resp['headers']['Vary'] == 'Accept-Encoding'
        ), f're-added, exactly one Vary: {coding}'


def test_static_compression_vary_merge_field_name_case(temp_dir):
    # A configured key of "vary" is still merged rather than emitted beside
    # the generated field.
    #
    # Measured limit: this does NOT pin the nxt_strncasecmp(f->name, "Vary")
    # comparison inside nxt_http_comp_merge_vary().  Making that comparison
    # case-sensitive leaves this test passing, because "response_headers"
    # matches the generated field case-insensitively itself and replaces its
    # value, so the field reaching the merge is still named "Vary" whatever
    # the configuration wrote.  Pinning the merge's own field-name comparison
    # needs a header authored by an application, which no test here can do --
    # see the note on the uncovered application path below.
    assert 'success' in client.conf(
        {
            "share": f'{temp_dir}/assets$uri',
            "response_headers": {"vary": "Origin"},
        },
        'routes/0/action',
    ), 'configure'

    resp = client.get(
        url='/big.css',
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Accept-Encoding': 'gzip',
        },
    )

    assert resp['status'] == 200, 'status 200'
    assert resp['headers']['Vary'] == 'Origin, Accept-Encoding', 'merged'


def test_static_compression_vary_merge_identity(temp_dir):
    # r->resp.vary_accept_encoding is set in nxt_http_comp_check_acceptable()
    # before any coding is chosen, so the merge and the re-assert both run for
    # an identity response too.  The identity response is precisely the one a
    # cache must not reuse for a gzip-capable client, so a merge that only
    # worked on the coded path would leave the hole open from the other side.
    for configured, expected in (
        ('Origin', 'Origin, Accept-Encoding'),
        ('*', '*'),
        ('Accept-Encoding', 'Accept-Encoding'),
    ):
        assert 'success' in client.conf(
            {
                "share": f'{temp_dir}/assets$uri',
                "response_headers": {"Vary": configured},
            },
            'routes/0/action',
        ), f'configure {configured!r}'

        resp = client.get(
            url='/big.css',
            headers={'Host': 'localhost', 'Connection': 'close'},
        )

        assert resp['status'] == 200, f'status 200: {configured!r}'
        assert (
            'Content-Encoding' not in resp['headers']
        ), f'not compressed: {configured!r}'
        assert (
            resp['headers']['Vary'] == expected
        ), f'merged on identity too: {configured!r}'


# Uncovered by design, recorded so the gap is not mistaken for coverage:
# every test above drives the merge through "response_headers" against a
# "share", so the pre-existing Vary is always one Unit itself generated and
# response_headers then replaced.  A Vary authored by an *application* reaches
# nxt_http_comp_merge_vary() by the other caller,
# nxt_router_response_ready_handler(), which copies the app's fields into
# r->resp before nxt_http_comp_check_acceptable() runs.  Any CORS application
# emitting "Vary: Origin" takes that path, and nothing here exercises it --
# including the merge's own case-insensitive field-name match.  Covering it
# needs a language-module test, not a static one.


def _raw_get(url='/big.css', method='GET', **headers):
    # Raw bytes: the body has to be decompressed, so it must not be decoded.
    raw = client.http(
        method,
        url=url,
        headers={'Host': 'localhost', 'Connection': 'close', **headers},
        encoding='latin-1',
        read_buffer_size=1024 * 1024,
        raw_resp=True,
    )
    head, _, body = raw.partition('\r\n\r\n')
    lines = head.split('\r\n')
    status = int(lines[0].split(' ')[1])
    hdrs = dict(line.split(': ', 1) for line in lines[1:])
    body = body.encode('latin-1')

    if hdrs.get('Transfer-Encoding') == 'chunked':
        body = client._parse_chunked_body(body)

    return status, hdrs, body


def _age(path):
    # The ETag of a file written in the current second is weak by design
    # (see test_static.py).  Move the mtime back, so that a weak ETag can
    # come only from compression.
    when = os.stat(path).st_mtime - 10
    os.utime(path, (when, when))


def test_static_compression_range_identity_refused(temp_dir):
    # A Range is served as identity -- coding a byte slice would compress the
    # wrong bytes -- so a client that sent "identity;q=0" must not be given
    # one: it asked not to receive the file's own bytes and a 206 is exactly
    # those.  The request is still serveable, because it named a coding Unit
    # has, so the Range is dropped and the full 200 is sent in that coding.
    #
    # Without the fix this is a 206 carrying identity bytes to a client that
    # refused identity, which is what #355 reports.
    data = Path(f'{temp_dir}/assets/big.css').read_bytes()

    status, headers, body = _raw_get(
        **{'Accept-Encoding': 'gzip, identity;q=0', 'Range': 'bytes=0-9'}
    )

    assert status == 200, 'the Range is dropped, not the request'
    assert headers.get('Content-Encoding') == 'gzip', 'served as gzip'
    assert 'Content-Range' not in headers, 'no Content-Range on the full 200'
    assert gzip.decompress(body) == data, 'the whole file, correctly coded'


def test_static_compression_svgz_not_compressed_twice(temp_dir):
    # A ".svgz" file already has gzip coding.  With every type compressed,
    # it must still go out as its stored bytes: one gzip layer, a strong
    # ETag, and no Vary, because the coding is not negotiated.  Before, it
    # had no type, so it was compressed again and labelled with one "gzip".
    svg = b'<svg xmlns="http://www.w3.org/2000/svg"/>' * 10
    data = gzip.compress(svg, mtime=0)
    path = f'{temp_dir}/assets/a.svgz'
    Path(path).write_bytes(data)
    when = os.stat(path).st_mtime - 2
    os.utime(path, (when, when))

    assert 'success' in client.conf_delete(
        'settings/http/compression/types'
    ), 'compress every type'

    status, headers, body = _raw_get(
        url='/a.svgz', **{'Accept-Encoding': 'gzip'}
    )
    assert status == 200
    assert headers.get('Content-Type') == 'image/svg+xml'
    assert headers.get('Content-Encoding') == 'gzip'
    assert body == data, 'the stored bytes, not compressed again'
    assert gzip.decompress(body) == svg
    assert not headers['ETag'].startswith('W/'), 'strong ETag'
    assert 'Vary' not in headers

    # "identity;q=0" does not drop the Range: the file is not sent as
    # identity, and the slice is of the gzip bytes.
    status, headers, body = _raw_get(
        url='/a.svgz',
        **{'Accept-Encoding': 'gzip, identity;q=0', 'Range': 'bytes=0-9'},
    )
    assert status == 206
    assert headers.get('Content-Encoding') == 'gzip'
    assert headers['Content-Range'] == f'bytes 0-9/{len(data)}'
    assert body == data[:10]

    # A client that accepts no coding still gets the gzip bytes, with 200.
    # This is intended: no other representation of the file exists.  For a
    # file that can be sent as identity, the second header gives 406.
    for accept in ('identity;q=0', 'identity;q=0, *;q=0'):
        status, headers, body = _raw_get(
            url='/a.svgz', **{'Accept-Encoding': accept}
        )
        assert status == 200, accept
        assert headers.get('Content-Encoding') == 'gzip', accept
        assert body == data, accept

    assert (
        _raw_get(**{'Accept-Encoding': 'identity;q=0, *;q=0'})[0] == 406
    ), 'big.css: nothing acceptable'


def test_static_compression_identity_refused_below_min_length():
    # "min_length" is 10 and tiny.css is two bytes.  So the gzip that made
    # this request serveable is never applied, and the fallback is the
    # identity that the client refused.  The answer is 406, with a Range and
    # without one: the Range is not what makes the request unserveable.
    for extra in ({}, {'Range': 'bytes=0-1'}):
        status, headers, _ = _raw_get(
            '/tiny.css',
            **{'Accept-Encoding': 'gzip, identity;q=0', **extra},
        )
        assert status == 406, 'a below-minimum gzip is not available'
        assert 'Content-Encoding' not in headers
        assert 'Content-Range' not in headers


def test_static_compression_identity_refused_without_eligible_coding():
    # The configured compressor applies only to text/css.  This extensionless
    # file has no media type.  So no coding is applied to it, and identity is
    # again all that is left.  This client refused identity.
    for extra in ({}, {'Range': 'bytes=0-1'}):
        status, headers, _ = _raw_get(
            '/raw',
            **{'Accept-Encoding': 'gzip, identity;q=0', **extra},
        )
        assert status == 406, 'no configured coding can serve this response'
        assert 'Content-Encoding' not in headers
        assert 'Content-Range' not in headers


def test_static_compression_identity_refused_zero_length(temp_dir):
    # A zero-length response transfers no representation bytes.  So there is
    # nothing that the client refused, and the response is not negotiated.
    # It stays 200, and a Range against it keeps its 416.
    Path(f'{temp_dir}/assets/empty.css').write_bytes(b'')

    status, headers, body = _raw_get(
        '/empty.css', **{'Accept-Encoding': 'gzip, identity;q=0'}
    )

    assert status == 200, 'no bytes to refuse'
    assert 'Content-Encoding' not in headers
    assert body == b''

    for accept in ('gzip, identity;q=0', 'gzip'):
        status, headers, _ = _raw_get(
            '/empty.css', **{'Accept-Encoding': accept, 'Range': 'bytes=0-4'}
        )

        assert status == 416, f'a range against no bytes: {accept!r}'
        assert headers['Content-Range'] == 'bytes */0'


def test_static_compression_406_varies_on_accept_encoding():
    # A 406 from negotiation depends on Accept-Encoding, like each negotiated
    # response.  Without "Vary: Accept-Encoding", a cache that stores error
    # responses can give this 406 to a later client that accepts identity.
    for url, accept in (
        ('/big.css', 'identity;q=0, *;q=0'),  # nothing acceptable
        ('/tiny.css', 'gzip, identity;q=0'),  # gzip below "min_length"
        ('/raw', 'gzip, identity;q=0'),  # media type outside "types"
    ):
        status, headers, _ = _raw_get(url, **{'Accept-Encoding': accept})
        assert status == 406, f'{url} {accept!r}'
        assert headers.get('Vary') == 'Accept-Encoding', f'{url} {accept!r}'


def test_static_compression_min_length_is_per_compressor():
    # "min_length" belongs to each compressor.  When the coding with the
    # highest weight is below its own minimum, the next coding can still be
    # above its minimum.  gzip is at 1000 and deflate at 0, and tiny.css is
    # two bytes: it is serveable as deflate.  Before, gzip was selected on
    # its weight alone, and the response was identity.  For a client that
    # refused identity, that was a 406 for a request that can be satisfied.
    assert 'success' in client.conf(
        {
            "types": ["text/css"],
            "compressors": [
                {"encoding": "gzip", "min_length": 1000},
                {"encoding": "deflate", "min_length": 0},
            ],
        },
        'settings/http/compression',
    ), 'two compressors, different minimums'

    for extra in ({}, {'Accept-Encoding': 'gzip, deflate;q=0.5, identity;q=0'}):
        headers = {'Accept-Encoding': 'gzip, deflate;q=0.5', **extra}

        status, hdrs, body = _raw_get('/tiny.css', **headers)

        assert status == 200, f'deflate can serve it: {headers}'
        assert hdrs.get('Content-Encoding') == 'deflate', 'the eligible coding'
        assert zlib.decompress(body) == b'ok', 'round-trips'

    # The weight order still decides between codings that can all be applied.
    status, hdrs, _ = _raw_get(
        '/big.css', **{'Accept-Encoding': 'gzip, deflate;q=0.5'}
    )

    assert status == 200, 'both are above their minimum here'
    assert hdrs.get('Content-Encoding') == 'gzip', 'the highest weight wins'


def test_static_compression_wildcard_stands_for_every_coding(temp_dir):
    # Sect. 12.5.3: "The asterisk '*' symbol in an Accept-Encoding field
    # matches any available content coding not explicitly listed in the
    # field."  So "*" is not a synonym for identity.  It offers each enabled
    # coding that the client did not name, at its own weight.
    #
    # Before, "*" was read as identity only.  Then it could not select a
    # compressor.  This request refuses identity and accepts everything else,
    # and it was answered 406 although gzip was enabled, above its
    # "min_length" and inside "types".
    data = Path(f'{temp_dir}/assets/big.css').read_bytes()

    status, headers, body = _raw_get(
        **{'Accept-Encoding': 'identity;q=0, *;q=1'}
    )

    assert status == 200, 'the wildcard offers gzip'
    assert headers.get('Content-Encoding') == 'gzip', 'served as gzip'
    assert gzip.decompress(body) == data, 'the whole file, correctly coded'

    # The wildcard does not match a coding that the field names.  That coding
    # keeps its own weight, however low.  gzip is listed at 0.1, so gzip is
    # worth 0.1.  gzip is the only compressor, so it is still the only coding
    # left when identity is refused.
    status, headers, body = _raw_get(
        **{'Accept-Encoding': 'identity;q=0, *;q=0.5, gzip;q=0.1'}
    )

    assert status == 200, 'an explicitly named gzip is still acceptable'
    assert headers.get('Content-Encoding') == 'gzip', 'at its own weight'
    assert gzip.decompress(body) == data

    # The wildcard does not bring back a coding that the field refused.
    # gzip is out, and "*" offers identity here.
    status, headers, body = _raw_get(**{'Accept-Encoding': 'gzip;q=0, *;q=1'})

    assert status == 200, 'the wildcard still offers identity'
    assert 'Content-Encoding' not in headers, 'gzip was refused by name'
    assert body == data

    # A named coding wins a tie with the wildcard.  The wildcard is the
    # weaker statement, about a coding that the client did not name.
    for spelling in ('gzip, *', 'gzip;q=0.5, *;q=0.5'):
        status, headers, _ = _raw_get(**{'Accept-Encoding': spelling})

        assert status == 200, f'tie with the wildcard: {spelling!r}'
        assert headers.get('Content-Encoding') == 'gzip', 'the named coding'

    # When the field names no coding, the wildcard covers identity too, and
    # identity takes the tie: nothing has to be applied to send it.
    for spelling in ('*', '*;q=1'):
        status, headers, body = _raw_get(**{'Accept-Encoding': spelling})

        assert status == 200, f'the bare wildcard: {spelling!r}'
        assert 'Content-Encoding' not in headers, 'identity takes the tie'
        assert body == data


def test_static_compression_wildcard_skips_inapplicable_coding(temp_dir):
    # The wildcard can stand only for a coding that is really applied.  gzip
    # is the only compressor, and tiny.css is below its "min_length".  So "*"
    # can offer only the identity that this client refused: 406, not a 200 of
    # the bytes it refused.
    status, headers, _ = _raw_get(
        '/tiny.css', **{'Accept-Encoding': 'identity;q=0, *;q=1'}
    )

    assert status == 406, 'a below-minimum gzip is not available to "*"'
    assert 'Content-Encoding' not in headers

    # "min_length" is set per compressor, so the wildcard must look past the
    # first one.  gzip is at 1000 and deflate at 0, and tiny.css is two
    # bytes: "*" offers deflate, and the request is serveable.
    assert 'success' in client.conf(
        {
            "types": ["text/css"],
            "compressors": [
                {"encoding": "gzip", "min_length": 1000},
                {"encoding": "deflate", "min_length": 0},
            ],
        },
        'settings/http/compression',
    ), 'two compressors, different minimums'

    status, headers, body = _raw_get(
        '/tiny.css', **{'Accept-Encoding': 'identity;q=0, *;q=1'}
    )

    assert status == 200, 'the wildcard reaches the eligible coding'
    assert headers.get('Content-Encoding') == 'deflate', 'the one that applies'
    assert zlib.decompress(body) == b'ok', 'round-trips'

    # A coding that the wildcard offers at a higher weight wins against a
    # coding that the field names at a lower weight: deflate at the wildcard
    # weight 0.5 beats the named gzip at 0.1.
    status, headers, body = _raw_get(
        **{'Accept-Encoding': 'identity;q=0, *;q=0.5, gzip;q=0.1'}
    )

    assert status == 200
    assert headers.get('Content-Encoding') == 'deflate', 'the higher weight'
    assert zlib.decompress(body) == Path(
        f'{temp_dir}/assets/big.css'
    ).read_bytes()


def test_static_compression_wildcard_without_compressors(temp_dir):
    # With no compressor enabled, identity is the only available coding.  So
    # identity is all that "*" can stand for, and this client refused it.
    assert 'success' in client.conf_delete(
        'settings/http/compression'
    ), 'compression off'

    for spelling in (
        'identity;q=0, *;q=1',
        'identity;q=0, *;q=0.5, gzip;q=0.1',
    ):
        status, headers, _ = _raw_get(**{'Accept-Encoding': spelling})

        assert status == 406, f'"*" has only identity to offer: {spelling!r}'
        assert 'Content-Encoding' not in headers

    # The wildcard still accepts identity when no token named it.
    status, headers, body = _raw_get(**{'Accept-Encoding': 'gzip;q=0, *;q=1'})

    assert status == 200, 'identity is what the wildcard offers'
    assert 'Content-Encoding' not in headers
    assert body == Path(f'{temp_dir}/assets/big.css').read_bytes()


def test_static_compression_range_identity_refused_guards(temp_dir):
    # The cases either side of it, which must not move.
    size = Path(f'{temp_dir}/assets/big.css').stat().st_size

    # Identity acceptable: a Range is still a 206 of identity bytes, which is
    # deliberate and is what every other server does.
    status, headers, body = _raw_get(
        **{'Accept-Encoding': 'gzip', 'Range': 'bytes=0-9'}
    )
    assert status == 206, 'gzip alone still gets its partial content'
    assert 'Content-Encoding' not in headers, 'a 206 carries no coding'
    assert headers['Content-Range'] == f'bytes 0-9/{size}'
    assert body == b'body{color'

    # Nothing acceptable at all is 406, whether or not a Range is present.
    # That outranks the Range and is unchanged by this fix.
    for extra in ({}, {'Range': 'bytes=0-9'}):
        status, _, _ = _raw_get(
            **{'Accept-Encoding': 'identity;q=0, *;q=0', **extra}
        )
        assert status == 406, 'unacceptable outranks any Range'

    # Refusing identity without a Range was already correct: full gzip 200.
    status, headers, _ = _raw_get(**{'Accept-Encoding': 'gzip, identity;q=0'})
    assert status == 200
    assert headers.get('Content-Encoding') == 'gzip'

    # An explicitly named identity outranks the wildcard.  The client refused
    # everything it did not name and then named identity as acceptable, so a
    # 206 of identity bytes is exactly what it asked for.  Reading the
    # wildcard as a veto here drops a range the client could take.
    status, headers, body = _raw_get(
        **{
            'Accept-Encoding': 'gzip, identity;q=0.5, *;q=0',
            'Range': 'bytes=0-9',
        }
    )
    assert status == 206, 'an explicit identity;q>0 keeps its range'
    assert 'Content-Encoding' not in headers
    assert headers['Content-Range'] == f'bytes 0-9/{size}'
    assert body == b'body{color'

    # A content coding is a token and tokens are case-insensitive
    # (Sect. 8.4.1), so "Identity;q=0" refuses identity just as "identity;q=0"
    # does.  A case-sensitive compare drops the refusal on the floor and
    # serves the 206 this whole test exists to prevent.
    status, headers, _ = _raw_get(
        **{'Accept-Encoding': 'gzip, Identity;q=0', 'Range': 'bytes=0-9'}
    )
    assert status == 200, 'a mixed-case identity token still refuses'
    assert headers.get('Content-Encoding') == 'gzip'

    # The weight is "('q' / 'Q') '=' qvalue" (Sect. 12.4.2), and an ABNF
    # literal is case-insensitive anyway.  A strstr() for ";q=" alone misses
    # ";Q=", and for identity a missed weight is a missed refusal -- the
    # request gets the 206 of identity bytes it asked not to receive.
    status, headers, _ = _raw_get(
        **{'Accept-Encoding': 'gzip, identity;Q=0', 'Range': 'bytes=0-9'}
    )
    assert status == 200, 'an uppercase Q still refuses'
    assert headers.get('Content-Encoding') == 'gzip'

    # "*" is a tchar, so "*foo" is a legal coding name that Unit does not
    # have -- not the wildcard.  Matching the wildcard on the first byte
    # alone made an unknown coding refuse identity and cost the client a
    # range it could have taken.
    status, headers, body = _raw_get(
        **{'Accept-Encoding': 'gzip, *foo;q=0', 'Range': 'bytes=0-9'}
    )
    assert status == 206, 'an unknown coding is not the wildcard'
    assert 'Content-Encoding' not in headers
    assert headers['Content-Range'] == f'bytes 0-9/{size}'
    assert body == b'body{color'

    # OWS is SP or HTAB (Sect. 5.6.3) and is legal either side of the
    # weight's semicolon.  Stripping only the space left the tab forms
    # unparsed, so the element read as an unknown coding and took its
    # refusal with it.
    for spelling in (
        'gzip, identity;	q=0',
        'gzip, identity	;q=0',
        'gzip, identity; q=0',
    ):
        status, headers, _ = _raw_get(
            **{'Accept-Encoding': spelling, 'Range': 'bytes=0-9'}
        )
        assert status == 200, f'whitespace in the weight: {spelling!r}'
        assert headers.get('Content-Encoding') == 'gzip'

    # Sect. 5.3: a list-valued field may arrive as several lines and must be
    # read as one value joined by commas.  A variable query answers with the
    # first matching field only, so the second line went unread: in this order
    # the refusal was lost and the 206 went out anyway, and in the other order
    # the gzip the client would have taken was never seen and it drew a 406.
    for lines_ae in (['gzip', 'identity;q=0'], ['identity;q=0', 'gzip']):
        status, headers, _ = _raw_get(
            **{'Accept-Encoding': lines_ae, 'Range': 'bytes=0-9'}
        )
        assert status == 200, f'repeated field: {lines_ae!r}'
        assert headers.get('Content-Encoding') == 'gzip'

    # Ignoring the Range is all or nothing.  An unsatisfiable range from a
    # client that refused identity would otherwise draw a 416 whose
    # "Content-Range: bytes */size" reports the size of the very
    # representation it refused.
    status, headers, _ = _raw_get(
        **{'Accept-Encoding': 'gzip, identity;q=0', 'Range': 'bytes=99999-'}
    )
    assert status == 200, 'unsatisfiable range is ignored too'
    assert headers.get('Content-Encoding') == 'gzip'
    assert 'Content-Range' not in headers

    # A client that accepts identity still gets its 416.
    status, headers, _ = _raw_get(
        **{'Accept-Encoding': 'gzip', 'Range': 'bytes=99999-'}
    )
    assert status == 416, 'an ordinary unsatisfiable range is still 416'
    assert headers['Content-Range'] == f'bytes */{size}'


def test_static_compression_malformed_weight(temp_dir):
    # A qvalue is "('0' ['.' 0*3DIGIT]) / ('1' ['.' 0*3('0')])" (Sect.
    # 12.4.2).  strtod() takes no digits at all from "q=" and "q=abc" and
    # reports 0, reads "q=0x0" as hexadecimal and "q=0e0" as an exponent, so
    # every one of these was read as an explicit refusal and answered 406 to
    # a client that refused nothing.
    size = Path(f'{temp_dir}/assets/big.css').stat().st_size

    for weight in ('', 'abc', '0x0', '0e0', 'nan', '.5', '2', '1.5'):
        status, headers, body = _raw_get(
            **{'Accept-Encoding': f'identity;q={weight}'}
        )
        assert status == 200, f'a malformed weight is not a refusal: {weight!r}'
        assert 'Content-Encoding' not in headers
        assert len(body) == size

    # "q=nan" was worse than a refusal on any other coding: a NaN compares
    # false against both range bounds, so the element survived the check, and
    # false against the running best weight, so it was then selected.
    status, headers, body = _raw_get(**{'Accept-Encoding': 'gzip;q=nan'})
    assert status == 200
    assert 'Content-Encoding' not in headers, 'a NaN weight selects nothing'
    assert len(body) == size

    # A well-formed zero still refuses, including a fraction longer than the
    # grammar's three digits: being strict about the digit count would read a
    # refusal as an acceptance, which is the wrong way to be strict.
    for weight in ('0', '0.0', '0.000', '0.0000'):
        status, _, _ = _raw_get(**{'Accept-Encoding': f'identity;q={weight}'})
        assert status == 406, f'a well-formed zero still refuses: {weight!r}'

    # A parameter after the weight does not make the weight malformed.
    status, headers, _ = _raw_get(**{'Accept-Encoding': 'gzip;q=0.5;ext=1'})
    assert status == 200
    assert headers.get('Content-Encoding') == 'gzip', 'q=0.5 then an extension'


def _precompressed(temp_dir, response_headers):
    # A precompressed copy served as "$uri.gz", the usual way to serve such
    # files with Unit.  No "types": the ".gz" extension has no media type.
    # So every coding in "compressors" applies to it, as in issue 557.
    stored = gzip.compress(b'body{color:red}' * 500)
    Path(f'{temp_dir}/assets/pre.css.gz').write_bytes(stored)
    _age(f'{temp_dir}/assets/pre.css.gz')

    assert 'success' in client.conf(
        {"compressors": [{"encoding": "gzip", "level": 5}]},
        'settings/http/compression',
    ), 'compression without types'

    action = {"share": f'{temp_dir}/assets$uri.gz'}

    if response_headers is not None:
        action["response_headers"] = response_headers

    assert 'success' in client.conf(action, 'routes/0/action'), 'action'

    return stored


@pytest.mark.parametrize('name', ['Content-Encoding', 'content-encoding'])
def test_static_compression_response_headers_content_encoding(temp_dir, name):
    # https://github.com/freeunitorg/freeunit/issues/557: "response_headers"
    # are applied after the compressor ran.  Their Content-Encoding replaced
    # the one the compressor added, so the stored gzip bytes went out coded
    # a second time under a single "gzip", with a weakened ETag.
    stored = _precompressed(
        temp_dir, {"Content-Type": "text/css", name: "gzip"}
    )

    for method in ('GET', 'HEAD'):
        status, headers, body = _raw_get(
            url='/pre.css', method=method, **{'Accept-Encoding': 'gzip'}
        )

        assert status == 200, f'{method} status'
        assert headers[name] == 'gzip', f'{method} the configured coding'
        assert headers['Content-Length'] == str(len(stored)), (
            f'{method} the stored length'
        )
        assert not headers['ETag'].startswith('W/'), f'{method} strong ETag'

        if method == 'GET':
            assert body == stored, 'the stored bytes, coded once'
            assert gzip.decompress(body) == b'body{color:red}' * 500


def test_static_compression_precompressed_control(temp_dir):
    # The same share without a configured Content-Encoding is still
    # compressed.  So the test above passes because of the configured
    # field, not because this share is never compressed.
    stored = _precompressed(temp_dir, {"Content-Type": "text/css"})

    status, headers, body = _raw_get(
        url='/pre.css', **{'Accept-Encoding': 'gzip'}
    )

    assert status == 200, 'status'
    assert headers['Content-Encoding'] == 'gzip', 'compressed'
    assert headers['ETag'].startswith('W/'), 'weak ETag for the coded copy'
    assert gzip.decompress(body) == stored, 'gzip of the stored bytes'


def test_static_compression_response_headers_content_encoding_removed(
    temp_dir,
):
    # A null value removes the field.  The compressor must then not run,
    # or the gzip bytes go out with no Content-Encoding at all.  The body is
    # identity, so a client that refused identity still gets a 406.
    _age(f'{temp_dir}/assets/big.css')

    assert 'success' in client.conf(
        {
            "share": f'{temp_dir}/assets$uri',
            "response_headers": {"Content-Encoding": None},
        },
        'routes/0/action',
    ), 'configure'

    status, headers, body = _raw_get(**{'Accept-Encoding': 'gzip'})

    assert status == 200, 'status'
    assert 'Content-Encoding' not in headers, 'removed'
    assert headers['Content-Length'] == '7500', 'the identity length'
    assert body == b'body{color:red}' * 500, 'identity bytes'
    assert not headers['ETag'].startswith('W/'), 'strong ETag'

    status, _, _ = _raw_get(**{'Accept-Encoding': 'gzip, identity;q=0'})

    assert status == 406, 'identity refused'


def test_static_compression_response_headers_content_encoding_template(
    temp_dir,
):
    # A template value is resolved when compression is decided, with the
    # same code that later sets the field.  A value that is not safe in a
    # field is never sent.  So it must not keep the compressor out either,
    # or the body goes out with no Content-Encoding to a client that
    # refused identity.
    stored = _precompressed(
        temp_dir, {"Content-Type": "text/css", "Content-Encoding": "$arg_c"}
    )

    status, headers, body = _raw_get(
        url='/pre.css?c=gzip', **{'Accept-Encoding': 'gzip'}
    )

    assert status == 200, 'status'
    assert headers['Content-Encoding'] == 'gzip', 'the configured coding'
    assert body == stored, 'the stored bytes, coded once'

    status, headers, body = _raw_get(
        url='/pre.css?c=gzip%0d%0a',
        **{'Accept-Encoding': 'gzip, identity;q=0'},
    )

    assert status == 200, 'unsafe value: status'
    assert headers.get('Content-Encoding') == 'gzip', 'the compressor coding'
    assert gzip.decompress(body) == stored, 'gzip of the stored bytes'


def test_static_compression_response_headers_content_encoding_skipped_key(
    temp_dir,
):
    # Keys are applied in order, and an unsafe value skips its key.  So the
    # result comes from the last key that is not skipped: here the null,
    # which removes the field.  The body is identity, and a client that
    # refused identity gets 406.
    _precompressed(
        temp_dir,
        {
            "Content-Type": "text/css",
            "Content-Encoding": None,
            "content-encoding": "$arg_c",
        },
    )

    status, _, _ = _raw_get(
        url='/pre.css?c=gzip%0d%0a',
        **{'Accept-Encoding': 'gzip, identity;q=0'},
    )

    assert status == 406, 'identity refused'


def test_static_compression_response_headers_content_encoding_empty(
    temp_dir,
):
    # "$arg_c" with no "c" argument expands to an empty string, as "?c="
    # does.  An empty string is a value, not a removal: the field is sent
    # empty, nothing is compressed, and a client that refused identity gets
    # no 406.
    stored = _precompressed(
        temp_dir, {"Content-Type": "text/css", "Content-Encoding": "$arg_c"}
    )

    for url, accept in (
        ('/pre.css', 'gzip, identity;q=0'),
        ('/pre.css?c=', 'gzip'),
    ):
        status, headers, body = _raw_get(
            url=url, **{'Accept-Encoding': accept}
        )

        assert status == 200, f'{url} status'
        assert headers['Content-Encoding'] == '', f'{url} an empty field'
        assert body == stored, f'{url} the stored bytes'


def test_static_compression_response_headers_content_encoding_resolved_once(
    temp_dir,
):
    # The check resolves the value, and the header gets that same value.
    # "$response_header_*" is not cached, and the static handler adds
    # Accept-Ranges only after the check.  A second resolution at send
    # would give "bytes" here.
    stored = _precompressed(
        temp_dir,
        {
            "Content-Type": "text/css",
            "Content-Encoding": "$response_header_accept_ranges",
        },
    )

    status, headers, body = _raw_get(
        url='/pre.css', **{'Accept-Encoding': 'gzip'}
    )

    assert status == 200, 'status'
    assert headers['Accept-Ranges'] == 'bytes', 'Accept-Ranges is sent'
    assert headers['Content-Encoding'] == '', 'the value of the check'
    assert body == stored, 'the stored bytes'


def test_static_compression_level_above_int8(wait_for_record):
    # "level" was stored in one byte.  265 (0x109) became 9 on little-endian
    # and 0 on big-endian, both valid gzip levels, so there was no notice.
    # Now 265 is out of range, and the default level is used.
    assert 'success' in client.conf(
        {
            "types": ["text/css"],
            "compressors": [{"encoding": "gzip", "level": 265}],
        },
        'settings/http/compression',
    ), 'compression configure'

    assert (
        wait_for_record(
            r'Overriding invalid compression level for \[gzip\] \[265\]'
        )
        is not None
    ), 'level 265 is out of range'


def test_static_compression_head_matches_get(temp_dir):
    # https://github.com/freeunitorg/freeunit/issues/391: HEAD skipped the
    # compression step, so it answered with no Content-Encoding and the
    # identity length while GET answered gzip.  RFC 9110 Sect. 9.3.2: HEAD
    # carries the same fields as GET, less the ones learnt only while
    # generating the content.  The coded length is computed, not omitted.
    _age(f'{temp_dir}/assets/big.css')

    get_status, get_headers, body = _raw_get(
        method='GET', **{'Accept-Encoding': 'gzip'}
    )
    head_status, head_headers, head_body = _raw_get(
        method='HEAD', **{'Accept-Encoding': 'gzip'}
    )

    assert get_status == head_status == 200, 'status'
    assert get_headers['Content-Encoding'] == 'gzip', 'GET coded'
    assert gzip.decompress(body) == b'body{color:red}' * 500, 'GET body'

    assert head_headers.get('Content-Encoding') == 'gzip', 'HEAD coded'
    assert head_headers.get('Vary') == get_headers.get('Vary'), 'HEAD Vary'
    assert head_headers.get('ETag') == get_headers.get('ETag'), 'HEAD ETag'
    assert head_headers['ETag'].startswith('W/'), 'HEAD weak ETag'
    assert head_headers['Content-Length'] == get_headers['Content-Length'], (
        'HEAD gives the coded length GET sends'
    )
    assert int(head_headers['Content-Length']) == len(body), 'coded length'
    assert 'Transfer-Encoding' not in head_headers, 'HEAD not chunked'
    assert head_body == b'', 'HEAD has no body'

    # Identity is unchanged: no Accept-Encoding, the real length.
    _, plain_headers, _ = _raw_get(method='HEAD')
    assert 'Content-Encoding' not in plain_headers, 'identity HEAD'
    assert plain_headers['Content-Length'] == str(len('body{color:red}' * 500))


def _set_compressor(coding):
    """Configures one compressor for text/css, or skips the test."""

    resp = client.conf(
        {
            "types": ["text/css"],
            "compressors": [{"encoding": coding, "level": 5, "min_length": 10}],
        },
        'settings/http/compression',
    )

    if 'success' in resp:
        return

    if 'supported compressor' in resp.get('detail', ''):
        pytest.skip(f'unit built without {coding} compression support')

    pytest.fail(f'could not configure {coding} compression: {resp}')


@pytest.mark.parametrize('coding', ['gzip', 'zstd', 'br'])
def test_static_compression_head_length_many_chunks(temp_dir, coding):
    # More than one NXT_HTTP_STATIC_BUF_SIZE chunk (128 KiB): the HEAD sizing
    # pass has to flush at the same chunk boundaries as GET, and the coded
    # body of each compressor has to decode from the temp file.  zstd and br
    # flush every piece too, so their frames are built from several flush
    # blocks here.
    path = f'{temp_dir}/assets/huge.css'
    Path(path).write_bytes(
        b''.join(b'.c%d{color:#%06x}\n' % (i, i * 7919 % 0xFFFFFF)
                 for i in range(20000))
    )
    _age(path)

    decoders = {
        'gzip': gzip.decompress,
        'zstd': zstd_decompress,
        'br': brotli_decompress,
    }
    decode = decoders[coding]
    _set_compressor(coding)

    get_status, get_headers, body = _raw_get(
        url='/huge.css', **{'Accept-Encoding': coding}
    )
    head_status, head_headers, _ = _raw_get(
        url='/huge.css', method='HEAD', **{'Accept-Encoding': coding}
    )

    assert get_status == head_status == 200, 'status'
    assert get_headers.get('Content-Encoding') == coding, 'GET coded'
    assert decode(body) == Path(path).read_bytes(), 'GET body'
    assert head_headers.get('Content-Encoding') == coding, 'HEAD coded'
    assert head_headers['Content-Length'] == get_headers['Content-Length']
    assert int(head_headers['Content-Length']) == len(body)


def test_static_compression_incompressible_multi_piece(temp_dir):
    # A static file is compressed in 128 KiB pieces, each but the last ended
    # with a flush, into one buffer sized by the compressor's bound for the
    # whole file.  With zlib's 15-bit window that bound is tight, and an
    # incompressible file of several pieces filled the buffer about 5 bytes
    # per flush short: Z_FINISH did not complete and a truncated gzip body
    # was sent as a success.
    data = random.Random(42).randbytes(512 * 1024 + 7)
    Path(f'{temp_dir}/assets/noise.css').write_bytes(data)

    status, hdrs, body = _raw_get(
        url='/noise.css', **{'Accept-Encoding': 'gzip'}
    )

    assert status == 200, 'status'
    assert hdrs.get('Content-Encoding') == 'gzip', 'coded'
    assert gzip.decompress(body) == data, 'complete gzip stream'


def get_gzip(url):
    return client.get(
        url=url,
        headers={
            'Host': 'localhost',
            'Accept-Encoding': 'gzip',
            'Connection': 'close',
        },
    )


def test_static_compression_file_truncated(skip_alert, temp_dir):
    # Another process truncates the file while the router compresses it.
    # The router must refuse the request, not die of SIGBUS.
    skip_alert(r'process \d+ exited on signal')

    path = Path(f'{temp_dir}/assets/truncated.css')
    data = random.Random(0).randbytes(1024 * 1024) * 64
    path.write_bytes(data)

    with ThreadPoolExecutor(max_workers=1) as executor:
        future = executor.submit(get_gzip, '/truncated.css')

        # The compression of 64 MiB takes longer than this.
        time.sleep(0.3)
        os.truncate(path, 4096)

        assert future.result().get('status') == 500, 'truncated'

    assert get_gzip('/big.css')['status'] == 200, 'next request'


def test_static_compression_tmpdir_full(
    require, skip_alert, temp_dir, tmp_path
):
    # The file system of the temporary files has no space left.
    require({'privileged_user': True})

    skip_alert(
        r'process \d+ exited on signal',
        r'write to temporary file .* failed',
        r'pwrite\(.*No space left',
    )

    # A small file system over temp_dir hides what is there, also the assets.
    # So this file is in another directory, and unitd is configured before.
    for path in (tmp_path, *tmp_path.parents[:2]):
        path.chmod(0o755)

    path = tmp_path / 'random.css'
    path.write_bytes(random.Random(0).randbytes(1024 * 1024))

    assert 'success' in client.conf(
        f'"{tmp_path}$uri"', 'routes/0/action/share'
    ), 'share'

    mounted = subprocess.run(
        ['mount', '-t', 'tmpfs', '-o', 'size=64k,mode=1777', 'tmpfs', temp_dir],
        check=False,
        capture_output=True,
    )

    if mounted.returncode != 0:
        pytest.skip(f'could not mount a tmpfs: {mounted.stderr.decode()}')

    try:
        assert get_gzip('/random.css').get('status') == 500, 'no space'

    finally:
        subprocess.check_call(['umount', '-l', temp_dir])

    assert get_gzip('/random.css')['status'] == 200, 'next request'


@pytest.mark.parametrize('repeats', range(1, 7))
def test_static_compression_repeated_compressors(repeats):
    # "compressors" can repeat an encoding, so the index of an entry can be
    # equal to any small number.  One of these positions was read as "not
    # enabled"; which one depends on the libraries in the build.
    compressors = [{"encoding": "deflate"}] * repeats + [{"encoding": "gzip"}]

    assert 'success' in client.conf(
        compressors, 'settings/http/compression/compressors'
    )

    def get(accept_encoding):
        return client.get(
            url='/big.css',
            headers={
                'Host': 'localhost',
                'Accept-Encoding': accept_encoding,
                'Connection': 'close',
            },
        )

    resp = get('gzip, identity;q=0')
    assert resp['status'] == 200, 'named'
    assert resp['headers']['Content-Encoding'] == 'gzip', 'named coding'

    resp = get('gzip;q=0, deflate;q=0, identity;q=0, *')
    assert resp['headers'].get('Content-Encoding') != 'gzip', 'refused'
