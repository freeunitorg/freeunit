import os
import socket
import subprocess
import time
from pathlib import Path

import pytest

from unit.applications.proto import ApplicationProto

client = ApplicationProto()

PLAIN = 'plain-' * 20
BR = 'BR-bytes-of-app-css'
GZ = 'GZIP-bytes-of-app-css!!'
ZST = 'ZSTD-bytes-of-app-css-long!!'
CODED = {'br': ('.br', BR), 'gzip': ('.gz', GZ), 'zstd': ('.zst', ZST)}

# Older than any run of the test, so every validator is strong.
MTIME = 1_600_000_000


def write(path, data, mtime=MTIME):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(data, encoding='utf-8')
    os.utime(path, (mtime, mtime))


def write_all(path, data=PLAIN):
    write(path, data)
    for suffix, coded in CODED.values():
        write(f'{path}{suffix}', coded)


def share(temp_dir, precompressed=None, **action):
    if precompressed is None:
        precompressed = ['br', 'gzip', 'zstd']

    return {
        'share': f'{temp_dir}/assets$uri',
        'precompressed': precompressed,
        **action,
    }


def configure(action, compression=False):
    conf = {
        'listeners': {'*:8080': {'pass': 'routes'}},
        'routes': [{'action': action}],
    }

    if compression:
        conf['settings'] = {
            'http': {
                'compression': {
                    'types': ['text/*'],
                    'compressors': [{'encoding': 'gzip', 'min_length': 1}],
                }
            }
        }

    assert 'success' in client.conf(conf), 'configure'


@pytest.fixture(autouse=True)
def setup_method_fixture(temp_dir):
    write_all(f'{temp_dir}/assets/app.css')
    configure(share(temp_dir))


def request(method='get', url='/app.css', accept=None, **headers):
    headers = {
        'Host': 'localhost',
        'Connection': 'close',
        **{k.replace('_', '-'): v for k, v in headers.items()},
    }

    if accept is not None:
        headers['Accept-Encoding'] = accept

    return getattr(client, method)(
        url=url, headers=headers, encoding='latin-1'
    )


def check(resp, coding, plain=PLAIN):
    assert resp['status'] == 200, 'status'
    headers = resp['headers']
    body = plain if coding is None else CODED[coding][1]

    assert headers.get('Content-Encoding') == coding, 'coding'
    assert headers['Content-Length'] == str(len(body)), 'length'
    assert headers['Vary'] == 'Accept-Encoding', 'vary'
    assert resp['body'] == body, 'body'


@pytest.mark.parametrize(
    'accept, coding',
    [
        (None, None),
        ('', None),
        ('br', 'br'),
        ('gzip', 'gzip'),
        ('zstd', 'zstd'),
        ('GZip', 'gzip'),
        ('deflate', None),
        ('gzip, br, zstd', 'br'),
        ('gzip;q=0.9, br;q=0.8', 'gzip'),
        ('br;q=0.1, zstd;q=0.5, gzip;q=0.3', 'zstd'),
        ('br;q=0, gzip', 'gzip'),
        ('br;q=0', None),
        ('*', 'br'),
        ('br;q=0, *', 'gzip'),
        ('*;q=0, zstd', 'zstd'),
        ('gzip;q=0.5, *;q=0.8', 'br'),
        ('identity, br', 'br'),
        ('identity;q=1, br;q=0.5', None),
        ('identity;q=0.5, br;q=0.5', 'br'),
        ('identity;q=0.4, br;q=0.3, gzip;q=0.5', 'gzip'),
        ('identity;q=0.9, *;q=0.5', None),
        ('identity;q=0, br', 'br'),
        ('br ;\tQ=0.2, gzip;q=0.3', 'gzip'),
        ('br;q=x, gzip', 'gzip'),
        ('*br, brx', None),
    ],
)
def test_static_precompressed_negotiation(accept, coding):
    check(request(accept=accept), coding)


def test_static_precompressed_several_fields():
    check(request(accept=['br;q=0.2', 'gzip;q=0.4']), 'gzip')


@pytest.mark.parametrize(
    'order, coding',
    [(['zstd', 'br'], 'zstd'), (['gzip', 'br'], 'gzip'), ('gzip', 'gzip')],
)
def test_static_precompressed_order(temp_dir, order, coding):
    configure(share(temp_dir, order))

    check(request(accept='br, gzip, zstd'), coding)
    check(request(accept='*'), coding)


def test_static_precompressed_binary_and_big(temp_dir):
    data = bytes(range(256)) * 4096
    path = Path(f'{temp_dir}/assets/big.css')
    write(path, PLAIN)
    Path(f'{path}.gz').write_bytes(data)

    resp = request(url='/big.css', accept='gzip')

    assert resp['headers']['Content-Encoding'] == 'gzip', 'coding'
    assert resp['headers']['Content-Type'] == 'text/css', 'type'
    assert resp['body'].encode('latin-1') == data, 'body'


def test_static_precompressed_validators(temp_dir):
    # Same size and mtime in every file: only the coding can differ.
    for suffix in ('', '.br', '.gz', '.zst'):
        write(f'{temp_dir}/assets/same.css{suffix}', 'x' * 10)

    etags = {}

    for accept in (None, 'br', 'gzip', 'zstd'):
        resp = request(url='/same.css', accept=accept)
        headers = resp['headers']

        assert headers['Content-Type'] == 'text/css', 'type'
        assert headers['Accept-Ranges'] == 'bytes', 'ranges'
        assert headers['ETag'].startswith('"'), 'strong'
        etags[accept] = headers['ETag']

    assert len(set(etags.values())) == 4, 'distinct'


def test_static_precompressed_last_modified(temp_dir):
    write(f'{temp_dir}/assets/app.css.br', BR, MTIME + 86400)

    identity = request()['headers']['Last-Modified']
    coded = request(accept='br')['headers']['Last-Modified']

    assert identity == 'Sun, 13 Sep 2020 12:26:40 GMT', 'original'
    assert coded == 'Mon, 14 Sep 2020 12:26:40 GMT', 'sibling'


@pytest.mark.parametrize('suffix', ['br', 'gz', 'zst'])
def test_static_precompressed_stale(temp_dir, suffix):
    coding = {'br': 'br', 'gz': 'gzip', 'zst': 'zstd'}[suffix]
    path = f'{temp_dir}/assets/app.css.{suffix}'

    os.utime(path, (MTIME - 1, MTIME - 1))
    check(request(accept=coding), None)

    os.utime(path, (MTIME, MTIME))
    check(request(accept=coding), coding)

    os.utime(path, (MTIME + 1, MTIME + 1))
    check(request(accept=coding), coding)


@pytest.mark.parametrize(
    'kind', ['missing', 'unreadable', 'dir', 'fifo', 'socket', 'empty', 'loop']
)
def test_static_precompressed_bad_sibling(temp_dir, kind):
    path = f'{temp_dir}/assets/app.css.br'
    os.remove(path)
    sock = None

    if kind == 'unreadable':
        write(path, BR)
        os.chmod(path, 0)

    elif kind == 'dir':
        os.mkdir(path)

    elif kind == 'fifo':
        os.mkfifo(path)
        os.chmod(path, 0o644)

    elif kind == 'socket':
        sock = socket.socket(socket.AF_UNIX)
        sock.bind(path)

    elif kind == 'empty':
        write(path, '')

    elif kind == 'loop':
        os.symlink(path, path)

    check(request(accept='br, gzip;q=0.5'), 'gzip')
    check(request(accept='br'), None)

    if sock is not None:
        sock.close()

    if kind == 'loop':
        os.remove(path)


def test_static_precompressed_no_original(temp_dir):
    os.remove(f'{temp_dir}/assets/app.css')

    assert request(accept='br')['status'] == 404, 'no original'


def test_static_precompressed_head():
    for accept in (None, 'br', 'gzip'):
        get = request(accept=accept)
        head = request('head', accept=accept)

        for resp in (get, head):
            del resp['headers']['Date']

        assert head['headers'] == get['headers'], 'headers'
        assert head['body'] == '', 'no body'


def test_static_precompressed_conditional():
    etag = request(accept='br')['headers']['ETag']
    date = request(accept='br')['headers']['Last-Modified']

    resp = request(accept='br', If_None_Match=etag)
    assert resp['status'] == 304, 'if-none-match'
    assert resp['headers']['Vary'] == 'Accept-Encoding', '304 vary'
    assert 'Content-Encoding' not in resp['headers'], '304 coding'

    check(request(accept='gzip', If_None_Match=etag), 'gzip')
    check(request(If_None_Match=etag), None)

    resp = request(accept='br', If_Modified_Since=date)
    assert resp['status'] == 304, 'if-modified-since'
    assert resp['headers']['Vary'] == 'Accept-Encoding', '304 date vary'

    assert request(accept='br', If_Match=etag)['status'] == 200, 'if-match'

    resp = request(accept='gzip', If_Match=etag)
    assert resp['status'] == 412, 'if-match other coding'
    assert resp['headers']['Vary'] == 'Accept-Encoding', '412 vary'


def test_static_precompressed_range():
    etag = request(accept='br')['headers']['ETag']
    date = request(accept='br')['headers']['Last-Modified']

    for headers in ({}, {'If_Range': etag}):
        resp = request(accept='br', Range='bytes=3-7', **headers)

        assert resp['status'] == 206, 'status'
        assert resp['headers']['Content-Encoding'] == 'br', 'coding'
        assert resp['headers']['Content-Range'] == f'bytes 3-7/{len(BR)}'
        assert resp['headers']['Content-Length'] == '5', 'length'
        assert resp['headers']['Vary'] == 'Accept-Encoding', 'vary'
        assert resp['body'] == BR[3:8], 'bytes of the coded file'

    resp = request('head', accept='br', Range='bytes=3-7')
    assert resp['status'] == 206, 'head range'
    assert resp['headers']['Content-Range'] == f'bytes 3-7/{len(BR)}'

    # A tag of another coding, and a date, do not join a range to the copy.
    check(request(accept='gzip', Range='bytes=3-7', If_Range=etag), 'gzip')
    check(request(accept='br', Range='bytes=3-7', If_Range=date), 'br')
    # The date can be the one of a sibling, so the original gets no range.
    check(request(Range='bytes=3-7', If_Range=date), None)

    resp = request(accept='br', Range=f'bytes={len(BR)}-')
    assert resp['status'] == 416, 'unsatisfiable'
    assert resp['headers']['Content-Range'] == f'bytes */{len(BR)}'
    assert resp['headers']['Vary'] == 'Accept-Encoding', '416 vary'
    assert 'Content-Encoding' not in resp['headers'], '416 coding'


def test_static_precompressed_compression(temp_dir):
    configure(share(temp_dir), compression=True)

    # Served as stored: not compressed again, the tag stays strong.
    for accept, coding in (('br', 'br'), ('gzip', 'gzip')):
        resp = request(accept=accept)
        check(resp, coding)
        assert resp['headers']['ETag'].startswith('"'), 'strong'

    resp = request(accept='gzip', Range='bytes=0-3')
    assert resp['status'] == 206, 'range on the sibling'
    assert resp['body'] == GZ[:4], 'range bytes'

    # No sibling: the configured compression works as before.
    write(f'{temp_dir}/assets/only.css', PLAIN)
    resp = request(url='/only.css', accept='gzip, br')

    assert resp['headers']['Content-Encoding'] == 'gzip', 'on the fly'
    assert resp['headers']['ETag'].startswith('W/'), 'weak'
    assert resp['headers']['Vary'] == 'Accept-Encoding', 'one vary'


def test_static_precompressed_identity_refused(temp_dir):
    check(request(accept='br, identity;q=0'), 'br')
    check(request(accept='br, *;q=0'), 'br')

    write(f'{temp_dir}/assets/only.css', PLAIN)
    assert request(url='/only.css', accept='*;q=0')['status'] == 406, 'any'

    resp = request(url='/only.css', accept='br, identity;q=0')

    assert resp['status'] == 406, 'nothing acceptable'
    assert resp['headers']['Vary'] == 'Accept-Encoding', '406 vary'


def test_static_precompressed_types(temp_dir):
    write_all(f'{temp_dir}/assets/app.js')
    configure(share(temp_dir, types=['text/css']))

    resp = request(accept='br')
    check(resp, 'br')
    assert resp['headers']['Content-Type'] == 'text/css', 'type'

    assert request(url='/app.js', accept='br')['status'] == 403, 'filtered'
    assert request(url='/app.css.br')['status'] == 403, 'own name filtered'


def test_static_precompressed_index(temp_dir):
    write_all(f'{temp_dir}/assets/dir/index.html')

    resp = request(url='/dir/', accept='br')
    check(resp, 'br')
    assert resp['headers']['Content-Type'] == 'text/html', 'type'
    check(request(url='/dir/'), None)

    resp = request(url='/dir', accept='br')
    assert resp['status'] == 301, 'redirect'
    assert resp['headers']['Vary'] == 'Accept-Encoding', '301 vary'


def test_static_precompressed_shares_and_fallback(temp_dir):
    write_all(f'{temp_dir}/other/two.css')
    configure(
        {
            'share': [f'{temp_dir}/assets$uri', f'{temp_dir}/other$uri'],
            'precompressed': ['br'],
            'fallback': {'share': f'{temp_dir}/fallback$uri'},
        }
    )
    write_all(f'{temp_dir}/fallback/three.css')

    check(request(url='/two.css', accept='br'), 'br')

    # The fallback has no "precompressed" option.
    resp = request(url='/three.css', accept='br')
    assert resp['body'] == PLAIN, 'fallback'
    assert 'Vary' not in resp['headers'], 'fallback vary'
    assert 'Content-Encoding' not in resp['headers'], 'fallback coding'


def test_static_precompressed_absent(temp_dir):
    configure({'share': f'{temp_dir}/assets$uri'})

    resp = request(accept='br, gzip, zstd')
    assert resp['body'] == PLAIN, 'original'
    assert 'Content-Encoding' not in resp['headers'], 'coding'
    assert 'Vary' not in resp['headers'], 'vary'


def test_static_precompressed_svgz(temp_dir):
    write_all(f'{temp_dir}/assets/image.svgz')

    resp = request(url='/image.svgz', accept='br')
    assert resp['headers']['Content-Encoding'] == 'gzip', 'stored coding'
    assert resp['headers']['ETag'].endswith('-gzip"'), 'tag'
    assert resp['body'] == PLAIN, 'body'


@pytest.mark.parametrize('value', ['gzip', None])
def test_static_precompressed_response_headers(temp_dir, value):
    # The operator names the coding of the original, so it is what is sent.
    configure(share(temp_dir, response_headers={'Content-Encoding': value}))

    resp = request(accept='br')
    assert resp['headers'].get('Content-Encoding') == value, 'coding'
    assert resp['body'] == PLAIN, 'original'


def test_static_precompressed_follow_symlinks(require, temp_dir):
    require({'features': {'chroot': True}})

    path = f'{temp_dir}/assets/app.css.br'
    write(f'{temp_dir}/assets/target', BR)
    os.remove(path)
    os.symlink(f'{temp_dir}/assets/target', path)

    check(request(accept='br'), 'br')

    configure(share(temp_dir, follow_symlinks=False))

    check(request(accept='br'), None)
    check(request(accept='br, gzip'), 'gzip')


@pytest.mark.parametrize('variables', [False, True])
def test_static_precompressed_chroot(require, temp_dir, variables):
    require({'features': {'chroot': True}})

    write(f'{temp_dir}/outside', BR)
    path = f'{temp_dir}/assets/app.css.br'

    configure(
        share(
            temp_dir,
            chroot=f'{temp_dir}/assets',
            share=(
                f'{temp_dir}/assets$uri'
                if variables
                else f'{temp_dir}/assets/app.css'
            ),
        )
    )

    check(request(accept='br'), 'br')

    # A link out of "chroot" is resolved inside it, and finds nothing.
    os.remove(path)
    os.symlink(f'{temp_dir}/outside', path)

    check(request(accept='br'), None)
    check(request(accept='br, gzip'), 'gzip')


def test_static_precompressed_traverse_mounts(require, temp_dir):
    require({'features': {'chroot': True}})

    write(f'{temp_dir}/mounted', BR)
    path = f'{temp_dir}/assets/app.css.br'

    mounted = subprocess.run(
        ['mount', '--bind', f'{temp_dir}/mounted', path],
        check=False,
        capture_output=True,
    )

    if mounted.returncode != 0:
        pytest.skip(f'could not mount: {mounted.stderr.decode()}')

    try:
        check(request(accept='br'), 'br')

        # Under "chroot", only mounts below it count.
        configure(
            share(
                temp_dir, chroot=f'{temp_dir}/assets', traverse_mounts=False
            )
        )

        check(request(accept='br'), None)
        check(request(accept='br, gzip'), 'gzip')

    finally:
        subprocess.check_call(['umount', '-l', path])


def router_fds():
    out = subprocess.check_output(['ps', 'ax', '-o', 'pid,command']).decode()
    pids = [
        line.split()[0] for line in out.splitlines() if 'unit: router' in line
    ]
    assert len(pids) == 1, 'router pid'

    return len(os.listdir(f'/proc/{pids[0]}/fd'))


def test_static_precompressed_descriptors(temp_dir):
    for name in ('dir.css', 'stale.css', 'empty.css'):
        write(f'{temp_dir}/assets/{name}', PLAIN)

    os.mkdir(f'{temp_dir}/assets/dir.css.br')
    write(f'{temp_dir}/assets/stale.css.br', BR, MTIME - 1)
    write(f'{temp_dir}/assets/empty.css.br', '')
    configure(share(temp_dir, chroot=f'{temp_dir}/assets'))

    def run():
        etag = request(accept='br')['headers']['ETag']

        for url in ('/app.css', '/dir.css', '/stale.css', '/empty.css'):
            for accept in (None, 'br', 'br, gzip', 'identity;q=0, br'):
                request(url=url, accept=accept)
                request('head', url=url, accept=accept)

        request(accept='br', If_None_Match=etag)
        request(accept='br', If_Match='"no"')
        request(accept='br', Range='bytes=1-2')
        request(accept='br', Range='bytes=1000-')

    run()
    time.sleep(0.2)
    before = router_fds()

    for _ in range(10):
        run()

    time.sleep(0.2)
    assert router_fds() <= before, 'descriptors'


@pytest.mark.parametrize(
    'value, error',
    [
        ([], 'at least one element'),
        ('', 'is unknown'),
        ([''], 'is unknown'),
        ('deflate', 'is unknown'),
        (['br', 'BR'], 'is unknown'),
        (['br', 'br'], 'more than once'),
        ([1], 'only string values'),
        (True, 'must be either'),
        ({}, 'must be either'),
    ],
)
def test_static_precompressed_invalid(value, error):
    resp = client.conf(
        {'share': '/blah', 'precompressed': value}, 'routes/0/action'
    )

    assert error in resp['detail'], resp
