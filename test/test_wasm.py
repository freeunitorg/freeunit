from pathlib import Path
import re

import pytest

from unit.applications.lang.wasm import ApplicationWasm
from unit.check.check_prerequisites import check_prerequisites
from unit.option import option

prerequisites = {'modules': {'wasm': 'any'}, 'features': {'clang_wasm': True}}

check_prerequisites(prerequisites)

client = ApplicationWasm()


def test_wasm_hello():
    client.load('hello')

    resp = client.get()

    assert resp['status'] == 200
    assert resp['body'] == 'Hello from wasm\n'


def test_wasm_access_filesystem():
    data = Path(option.temp_dir) / 'wasm_data'
    data.mkdir()
    (data / 'hello.txt').write_text('from the preopen\n')

    client.load('hello', access_filesystem=[f'{data}/'])

    resp = client.get(url=f'{data}/hello.txt')

    assert resp['status'] == 200
    assert resp['body'] == 'from the preopen\n'


def test_wasm_access_filesystem_denied():
    data = Path(option.temp_dir) / 'wasm_data'
    data.mkdir()
    (data / 'inside.txt').write_text('inside the preopen\n')
    outside = Path(option.temp_dir) / 'outside.txt'
    outside.write_text('outside the preopen\n')

    # A symlink inside the preopen pointing outside it does not escape, with
    # or without the trailing slash RUSTSEC-2026-0269 abused.
    (data / 'link').symlink_to(outside)

    client.load('hello', access_filesystem=[f'{data}/'])

    # The guest answers 404 for any fopen() failure, so a broken preopen would
    # pass every assertion below.  Read a real file first.
    resp = client.get(url=f'{data}/inside.txt')

    assert resp['status'] == 200
    assert resp['body'] == 'inside the preopen\n'

    resp = client.get(url=str(outside))

    assert resp['status'] == 404

    for url in (f'{data}/link', f'{data}/link/'):
        resp = client.get(url=url)

        assert resp['status'] == 404, url


def test_wasm_access_filesystem_missing(wait_for_record):
    missing = f'{option.temp_dir}/missing'

    client.load('hello', access_filesystem=[missing])

    assert client.get()['status'] == 200
    record = rf'failed to open directory \({re.escape(missing)}\)'
    assert wait_for_record(record) is not None


def test_wasm_malloc_handler_real_malloc():
    client.load('hello', malloc_handler='malloc')

    resp = client.get()

    assert resp['status'] == 200
    assert resp['body'] == 'Hello from wasm\n'


def test_wasm_malloc_at_memory_end():
    client.load('badmalloc', malloc_handler='edge_malloc')

    resp = client.get()

    assert resp['status'] == 200
    assert resp['body'] == 'accepted\n'


@pytest.mark.parametrize(
    'handler', ['bad_malloc_neg', 'bad_malloc_big', 'bad_malloc_end']
)
def test_wasm_malloc_out_of_range(handler, wait_for_record):
    client.load('badmalloc', malloc_handler=handler)

    assert client.get()['status'] == 503

    assert (
        wait_for_record(r'malloc handler returned offset \d+ outside memory')
        is not None
    )


def test_wasm_malloc_unaligned(wait_for_record):
    client.load('badmalloc', malloc_handler='bad_malloc_odd')

    assert client.get()['status'] == 503

    record = r'malloc handler returned offset \d+ that is not aligned'
    assert wait_for_record(record) is not None


# The guest exports "__heap_base" as a global and "memory" as a memory.
@pytest.mark.parametrize('handler', ['__heap_base', 'memory'])
def test_wasm_handler_not_function(handler, wait_for_record):
    client.load('hello', malloc_handler=handler)

    assert client.get()['status'] == 503

    record = rf'module export \({handler}\) is not a function'
    assert wait_for_record(record) is not None


def test_wasm_module_directory(wait_for_record):
    client.load('hello')

    assert 'success' in client.conf(
        f'"{option.temp_dir}"', 'applications/hello/module'
    )

    # A crash of the process is an alert, which fails the teardown check.
    assert client.get()['status'] == 503
    assert wait_for_record(r'module is not a regular file') is not None


def test_wasm_request_end_twice(findall, skip_alert):
    skip_alert(r'wasm trap|trap|unreachable')

    client.load('request_end')

    # The guest ends the response and then traps.  The host must not end
    # the request again.
    resp = client.get(url='/trap')
    assert resp['status'] == 200, 'trap status'
    assert resp['body'] == 'trap\n', 'trap body'

    resp = client.get()
    assert resp['status'] == 200, 'status after trap'
    assert resp['body'] == 'ok\n', 'body after trap'

    assert findall(r'exited on signal') == [], 'no crash'


def test_wasm_request_no_end():
    client.load('request_end')

    # The guest never calls luw_http_response_end().  The host ends the
    # request when the handler returns.
    resp = client.get(url='/noend', read_timeout=5)
    assert resp['status'] == 200, 'no end status'
    assert resp['body'] == 'noend\n', 'no end body'

    resp = client.get(read_timeout=5)
    assert resp['status'] == 200, 'status after no end'
    assert resp['body'] == 'ok\n', 'body after no end'


def test_wasm_request_init_ends_response(findall):
    # The hook ends the response, which releases the request.  The host must
    # not use the request again and must not call the request handler.
    client.load(
        'request_init',
        malloc_handler='request_init_malloc_handler',
        request_init_handler='luw_request_init_handler',
    )

    for _ in range(20):
        resp = client.get(read_timeout=5)
        assert resp['status'] == 200, 'status'
        assert resp['body'] == 'init\n', 'body'

    assert findall(r'\[alert\]|WASMTIME ERROR') == [], 'no late use'
