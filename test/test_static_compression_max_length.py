import gzip
import os
import zlib
from pathlib import Path

import pytest

from unit.applications.proto import ApplicationProto

client = ApplicationProto()

# The "max_length" of the gzip compressor below.
LIMIT = 1000


@pytest.fixture(autouse=True)
def setup_method_fixture(temp_dir):
    assets_dir = f'{temp_dir}/assets'
    Path(assets_dir).mkdir(parents=True, exist_ok=True)

    for name, size in [('under', LIMIT - 1), ('exact', LIMIT),
                       ('over', LIMIT + 1)]:
        path = f'{assets_dir}/{name}.css'
        Path(path).write_bytes(data(size))

        # An ETag of a file written in the current second is weak by design.
        # Move the mtime back, so a weak ETag comes only from compression.
        when = os.stat(path).st_mtime - 10
        os.utime(path, (when, when))

    assert 'success' in client.conf(
        {
            "settings": {"http": {"compression": compression(gz())}},
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"share": f'{assets_dir}$uri'}}],
        }
    ), 'compression configure'


def data(size):
    return (b'0123456789' * (size // 10 + 1))[:size]


def gz(**kwargs):
    return {"encoding": "gzip", "max_length": LIMIT, **kwargs}


def compression(*compressors):
    return {"types": ["text/css"], "compressors": list(compressors)}


def conf_compressors(*compressors):
    assert 'success' in client.conf(
        compression(*compressors), 'settings/http/compression'
    ), 'compressors'


def fetch(name, method='GET', accept='gzip', **headers):
    # latin-1 maps each byte to one character.
    raw = client.http(
        method,
        url=f'/{name}.css',
        headers={
            'Host': 'localhost',
            'Accept-Encoding': accept,
            'Connection': 'close',
            **headers,
        },
        encoding='latin-1',
        raw_resp=True,
    )
    head, _, body = raw.partition('\r\n\r\n')
    lines = head.split('\r\n')
    hdrs = dict(line.split(': ', 1) for line in lines[1:])
    body = body.encode('latin-1')

    if hdrs.get('Transfer-Encoding') == 'chunked':
        body = client._parse_chunked_body(body)

    return int(lines[0].split(' ')[1]), hdrs, body


def assert_identity(name, size, method='GET', accept='gzip'):
    status, headers, body = fetch(name, method, accept)

    assert status == 200, 'status'
    assert 'Content-Encoding' not in headers, 'identity'
    assert headers['Content-Length'] == str(size), 'length of the file'
    assert headers['Vary'] == 'Accept-Encoding', 'negotiated'
    assert not headers['ETag'].startswith('W/'), 'strong ETag'
    assert headers['Accept-Ranges'] == 'bytes', 'ranges'
    assert body == (data(size) if method == 'GET' else b''), 'body'


def assert_coded(name, size, encoding='gzip', accept='gzip'):
    decode = {'gzip': gzip.decompress, 'deflate': zlib.decompress}[encoding]

    status, headers, body = fetch(name, accept=accept)
    assert status == 200, 'status'
    assert headers.get('Content-Encoding') == encoding, 'coded'
    assert headers['ETag'].startswith('W/'), 'weak ETag'
    assert decode(body) == data(size), 'body'

    status, head, body = fetch(name, 'HEAD', accept)
    assert status == 200, 'HEAD status'
    assert head.get('Content-Encoding') == encoding, 'HEAD coded'
    assert head['Content-Length'] == headers['Content-Length'], 'HEAD length'
    assert body == b'', 'HEAD body'


@pytest.mark.parametrize(
    ('name', 'size'), [('under', LIMIT - 1), ('exact', LIMIT)]
)
def test_static_compression_max_length_within(name, size):
    assert_coded(name, size)


@pytest.mark.parametrize('method', ['GET', 'HEAD'])
def test_static_compression_max_length_over(method):
    assert_identity('over', LIMIT + 1, method)


@pytest.mark.parametrize('limit', [None, 0])
def test_static_compression_max_length_no_limit(limit):
    compressor = {"encoding": "gzip"}

    if limit is not None:
        compressor['max_length'] = limit

    conf_compressors(compressor)

    assert_coded('over', LIMIT + 1)


def test_static_compression_max_length_equals_min_length():
    conf_compressors(gz(min_length=LIMIT))

    assert_identity('under', LIMIT - 1)
    assert_coded('exact', LIMIT)
    assert_identity('over', LIMIT + 1)


@pytest.mark.parametrize('limit', [None, LIMIT + 1])
@pytest.mark.parametrize('accept', ['gzip, deflate;q=0.5', 'gzip, *;q=0.5'])
def test_static_compression_max_length_other_coding(limit, accept):
    # A coding over its limit is left out of the negotiation, as one below
    # its "min_length" is.  The next acceptable one is chosen, by name or
    # through "*".
    deflate = {"encoding": "deflate"}

    if limit is not None:
        deflate['max_length'] = limit

    # "*" stands for identity first, so identity must be named for "*" to
    # reach a compressor.
    if '*' in accept:
        accept += ', identity;q=0.1'

    conf_compressors(gz(), deflate)

    assert_coded('exact', LIMIT, 'gzip', accept)
    assert_coded('over', LIMIT + 1, 'deflate', accept)


def test_static_compression_max_length_identity_refused():
    for method in ['GET', 'HEAD']:
        status, headers, _ = fetch('over', method, 'gzip, identity;q=0')

        assert status == 406, 'nothing left to serve'
        assert headers['Vary'] == 'Accept-Encoding', 'Vary'
        assert 'Content-Encoding' not in headers

    assert_coded('exact', LIMIT, accept='gzip, identity;q=0')


@pytest.mark.parametrize(
    ('compressor', 'detail'),
    [
        ({"max_length": -1}, '"max_length" number must not be negative'),
        ({"max_length": "1"}, 'must be an integer'),
        ({"max_length": ""}, 'must be an integer'),
        ({"max_lenght": 1}, 'Unknown parameter "max_lenght"'),
        ({"min_length": 100, "max_length": 99}, '"max_length" number must be'),
    ],
)
def test_static_compression_max_length_invalid(compressor, detail):
    compressor = {"encoding": "gzip", **compressor}

    # The array form and the single object form.
    for value in ([compressor], compressor):
        resp = client.conf(value, 'settings/http/compression/compressors')

        assert 'error' in resp, 'refused'
        assert detail in resp['detail'], resp['detail']


def test_static_compression_max_length_min_length_raised():
    # The two options are checked against each other when either changes.
    path = 'settings/http/compression/compressors/0/min_length'

    assert 'error' in client.conf(str(LIMIT + 1), path), 'above max_length'
    assert 'success' in client.conf(str(LIMIT), path), 'equal'
    assert 'success' in client.conf(
        '0', 'settings/http/compression/compressors/0/max_length'
    ), 'no limit'
    assert 'success' in client.conf(str(LIMIT + 1), path), 'any minimum'
