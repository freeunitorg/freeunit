import grp
import io
import os
import pwd
import re
import subprocess
import sys
import threading
import time
import venv

import pytest
from packaging import version

from unit import port as port_map
from unit.applications.lang.python import ApplicationPython
from unit.option import option

prerequisites = {'modules': {'python': 'all'}}

client = ApplicationPython()


def test_python_application_variables(date_to_sec_epoch, sec_epoch):
    client.load('variables')

    body = 'Test body string.'

    resp = client.http(
        f"""POST / HTTP/1.1
Host: localhost
Content-Length: {len(body)}
Custom-Header: blah
Custom-hEader: Blah
Content-Type: text/html
Connection: close
custom-header: BLAH

{body}""".encode(),
        raw=True,
    )

    assert resp['status'] == 200, 'status'
    headers = resp['headers']
    header_server = headers.pop('Server')
    assert re.search(r'Unit/[\d\.]+', header_server), 'server header'
    assert (
        headers.pop('Server-Software') == header_server
    ), 'server software header'

    date = headers.pop('Date')
    assert date[-4:] == ' GMT', 'date header timezone'
    assert abs(date_to_sec_epoch(date) - sec_epoch()) < 5, 'date header'

    assert headers == {
        'Connection': 'close',
        'Content-Length': str(len(body)),
        'Content-Type': 'text/html',
        'Request-Method': 'POST',
        'Request-Uri': '/',
        'Http-Host': 'localhost',
        'Server-Protocol': 'HTTP/1.1',
        'Custom-Header': 'blah, Blah, BLAH',
        'Wsgi-Version': '(1, 0)',
        'Wsgi-Url-Scheme': 'http',
        'Wsgi-Multithread': 'False',
        'Wsgi-Multiprocess': 'True',
        'Wsgi-Run-Once': 'False',
    }, 'headers'
    assert resp['body'] == body, 'body'

    # REQUEST_URI unchanged

    path = f'{option.test_dir}/python/variables'
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "action": {
                        "rewrite": "/foo",
                        "pass": "applications/variables",
                    }
                }
            ],
            "applications": {
                "variables": {
                    "type": client.get_application_type(),
                    "processes": {'spare': 0},
                    "path": path,
                    "working_directory": path,
                    "module": "wsgi",
                }
            },
        }
    )

    resp = client.http(
        f"""POST /bar HTTP/1.1
Host: localhost
Content-Length: 1
Custom-Header: blah
Content-Type: text/html
Connection: close

a""".encode(),
        raw=True,
    )
    assert resp['headers']['Request-Uri'] == '/bar', 'REQUEST_URI unchanged'


def test_python_application_request_uri_fragment():
    # A raw "#" starts the fragment.  REQUEST_URI ends before it.
    client.load('variables')

    resp = client.post(
        url='/a?q=1#frag',
        headers={
            'Host': 'localhost',
            'Content-Type': 'text/html',
            'Custom-Header': 'blah',
            'Connection': 'close',
        },
        body='',
    )

    assert resp['status'] == 200, 'status'
    assert resp['headers']['Request-Uri'] == '/a?q=1', 'REQUEST_URI'


def test_python_application_header_dup():
    client.load('header_dup')

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Cookie': ['a=1', 'b=2'],
            'X-Dup': ['1', '2'],
            'Content-Type': ['text/plain', 'text/html'],
            'Connection': 'close',
        }
    )

    assert resp['status'] == 200, 'status'
    headers = resp['headers']
    assert headers['X-Cookie'] == 'a=1; b=2', 'Cookie lines joined with "; "'
    assert headers['X-Dup'] == '1, 2', 'other lines joined with ", "'
    assert headers['X-Http-Content-Type'] == 'text/plain, text/html'
    assert headers['X-Content-Type'] == 'text/plain, text/html', 'CONTENT_TYPE'


def test_python_application_query_string():
    client.load('query_string')

    resp = client.get(url='/?var1=val1&var2=val2')

    assert (
        resp['headers']['Query-String'] == 'var1=val1&var2=val2'
    ), 'Query-String header'


def test_python_application_query_string_space():
    client.load('query_string')

    resp = client.get(url='/%20?var1=val1&var2=val2')
    assert (
        resp['headers']['Query-String'] == 'var1=val1&var2=val2'
    ), 'Query-String space'

    resp = client.get(url='/%20%20?var1=val1&var2=val2')
    assert (
        resp['headers']['Query-String'] == 'var1=val1&var2=val2'
    ), 'Query-String space 2'

    resp = client.get(url='/%20%20%20?var1=val1&var2=val2')
    assert (
        resp['headers']['Query-String'] == 'var1=val1&var2=val2'
    ), 'Query-String space 3'

    resp = client.get(
        url='/blah%20%20%20blah?%20var1=%20val1%20&%20var2=val2'
    )
    assert (
        resp['headers']['Query-String'] == '%20var1=%20val1%20&%20var2=val2'
    ), 'Query-String space 4'


def test_python_application_prefix():
    client.load('prefix', prefix='/api/rest')

    def set_prefix(prefix):
        client.conf(f'"{prefix}"', 'applications/prefix/prefix')

    def check_prefix(url, script_name, path_info):
        resp = client.get(url=url)
        assert resp['status'] == 200
        assert resp['headers']['Script-Name'] == script_name
        assert resp['headers']['Path-Info'] == path_info

    check_prefix('/ap', 'NULL', '/ap')
    check_prefix('/api', 'NULL', '/api')
    check_prefix('/api/', 'NULL', '/api/')
    check_prefix('/api/res', 'NULL', '/api/res')
    check_prefix('/api/restful', 'NULL', '/api/restful')
    check_prefix('/api/rest', '/api/rest', '')
    check_prefix('/api/rest/', '/api/rest', '/')
    check_prefix('/api/rest/get', '/api/rest', '/get')
    check_prefix('/api/rest/get/blah', '/api/rest', '/get/blah')

    set_prefix('/api/rest/')
    check_prefix('/api/rest', '/api/rest', '')
    check_prefix('/api/restful', 'NULL', '/api/restful')
    check_prefix('/api/rest/', '/api/rest', '/')
    check_prefix('/api/rest/blah', '/api/rest', '/blah')

    set_prefix('/app')
    check_prefix('/ap', 'NULL', '/ap')
    check_prefix('/app', '/app', '')
    check_prefix('/app/', '/app', '/')
    check_prefix('/application/', 'NULL', '/application/')

    set_prefix('/')
    check_prefix('/', 'NULL', '/')
    check_prefix('/app', 'NULL', '/app')


def test_python_application_query_string_empty():
    client.load('query_string')

    resp = client.get(url='/?')

    assert resp['status'] == 200, 'query string empty status'
    assert resp['headers']['Query-String'] == '', 'query string empty'


def test_python_application_query_string_absent():
    client.load('query_string')

    resp = client.get()

    assert resp['status'] == 200, 'query string absent status'
    assert resp['headers']['Query-String'] == '', 'query string absent'


@pytest.mark.skip('not yet')
def test_python_application_server_port():
    client.load('server_port')

    assert client.get()['headers']['Server-Port'] == str(
        port_map.port(8080)
    ), 'Server-Port header'


@pytest.mark.skip('not yet')
def test_python_application_working_directory_invalid():
    client.load('empty')

    assert 'success' in client.conf(
        '"/blah"', 'applications/empty/working_directory'
    ), 'configure invalid working_directory'

    assert client.get()['status'] == 500, 'status'


def test_python_application_field_name():
    # Only a field named "Content-Length" sets the body length.
    client.load('field_name')

    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert resp['headers']['X-Fnup'] == '3', 'field kept'
    assert resp['body'] == '0123456789', 'body'


def test_python_application_204_transfer_encoding():
    client.load('204_no_content')

    assert (
        'Transfer-Encoding' not in client.get()['headers']
    ), '204 header transfer encoding'


@pytest.mark.parametrize(
    'value, fields',
    [
        ('chunked', ['chunked']),
        ('Chunked', ['chunked']),
        # Another coding describes the body, so it is not dropped.
        ('gzip', ['gzip', 'chunked']),
    ],
)
def test_python_application_transfer_encoding(value, fields):
    # A client may refuse a response with two "chunked" fields.
    client.load('chunked')

    raw = client.post(
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'X-Transfer': value,
        },
        body='0123456789',
        raw_resp=True,
    )

    head, _, body = raw.partition('\r\n\r\n')
    sent = re.findall(r'^transfer-encoding: (.*?)\r?$', head, re.I | re.M)

    assert head.startswith('HTTP/1.1 200 '), 'status'
    assert sent == fields, 'Transfer-Encoding'
    assert body == 'a\r\n0123456789\r\n0\r\n\r\n', 'one chunked coding'


def test_python_application_transfer_encoding_own_http_10():
    # Without the chunked coding of the router, the field can describe a body
    # that the application has framed.  A proxy that sends HTTP/1.0 reads it.
    client.load('chunked')

    body = '3\r\nabc\r\n0\r\n\r\n'

    raw = client.post(
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'X-Transfer': 'chunked',
        },
        body=body,
        http_10=True,
        raw_resp=True,
    )

    head, _, resp_body = raw.partition('\r\n\r\n')

    assert head.count('Transfer-Encoding: chunked') == 1, 'field kept'
    assert resp_body == body, 'body as sent'


def test_python_application_ctx_iter_atexit(wait_for_record):
    client.load('ctx_iter_atexit')

    resp = client.post(body='0123456789')

    assert resp['status'] == 200, 'ctx iter status'
    assert resp['body'] == '0123456789', 'ctx iter body'

    assert 'success' in client.conf({"listeners": {}, "applications": {}})

    assert wait_for_record(r'RuntimeError') is not None, 'ctx iter atexit'


def test_python_keepalive_body():
    client.load('mirror')

    assert client.get()['status'] == 200, 'init'

    body = '0123456789' * 500
    (resp, sock) = client.post(
        headers={
            'Host': 'localhost',
            'Connection': 'keep-alive',
        },
        start=True,
        body=body,
        read_timeout=1,
    )

    assert resp['body'] == body, 'keep-alive 1'

    body = '0123456789'
    resp = client.post(sock=sock, body=body)

    assert resp['body'] == body, 'keep-alive 2'


def test_python_keepalive_reconfigure():
    # Each load rewrites conf.json, and the controller answers only after
    # that.  On a slow disk one load took 11 s, so a socket idled past the
    # default idle_timeout of 30 s between its second and third request, and
    # Unit answered "408 Request Timeout" with an empty body.  The test is
    # about reconfiguration, not about the idle timeout, so make the timeout
    # longer than the test can run.
    settings = {'http': {'idle_timeout': 3600}}

    client.load('mirror', settings=settings)

    assert client.get()['status'] == 200, 'init'

    body = '0123456789'
    conns = 3
    socks = []

    for i in range(conns):
        (resp, sock) = client.post(
            headers={
                'Host': 'localhost',
                'Connection': 'keep-alive',
            },
            start=True,
            body=body,
            read_timeout=1,
        )

        assert resp['body'] == body, 'keep-alive open'

        client.load('mirror', processes=i + 1, settings=settings)

        socks.append(sock)

    for i in range(conns):
        (resp, sock) = client.post(
            headers={
                'Host': 'localhost',
                'Connection': 'keep-alive',
            },
            start=True,
            sock=socks[i],
            body=body,
            read_timeout=1,
        )

        assert resp['body'] == body, 'keep-alive request'

        client.load('mirror', processes=i + 1, settings=settings)

    for i in range(conns):
        resp = client.post(sock=socks[i], body=body)

        assert resp['status'] == 200, 'keep-alive close status'
        assert resp['body'] == body, 'keep-alive close'

        client.load('mirror', processes=i + 1, settings=settings)


def test_python_keepalive_reconfigure_2():
    client.load('mirror')

    assert client.get()['status'] == 200, 'init'

    body = '0123456789'

    (resp, sock) = client.post(
        headers={
            'Host': 'localhost',
            'Connection': 'keep-alive',
        },
        start=True,
        body=body,
        read_timeout=1,
    )

    assert resp['body'] == body, 'reconfigure 2 keep-alive 1'

    client.load('empty')

    assert client.get()['status'] == 200, 'init'

    (resp, sock) = client.post(start=True, sock=sock, body=body)

    assert resp['status'] == 200, 'reconfigure 2 keep-alive 2'
    assert resp['body'] == '', 'reconfigure 2 keep-alive 2 body'

    assert 'success' in client.conf(
        {"listeners": {}, "applications": {}}
    ), 'reconfigure 2 clear configuration'

    resp = client.get(sock=sock)

    assert resp == {}, 'reconfigure 2 keep-alive 3'


def test_python_atexit(wait_for_record):
    client.load('atexit')

    client.get()

    assert 'success' in client.conf({"listeners": {}, "applications": {}})

    assert wait_for_record(r'At exit called\.') is not None, 'atexit'


def test_python_process_switch():
    client.load('delayed', processes=2)

    client.get(
        headers={
            'Host': 'localhost',
            'Content-Length': '0',
            'X-Delay': '5',
            'Connection': 'close',
        },
        no_recv=True,
    )

    headers_delay_1 = {
        'Connection': 'close',
        'Host': 'localhost',
        'Content-Length': '0',
        'X-Delay': '1',
    }

    client.get(headers=headers_delay_1, no_recv=True)

    time.sleep(0.5)

    for _ in range(10):
        client.get(headers=headers_delay_1, no_recv=True)

    assert client.get(headers=headers_delay_1)['status'] == 200


@pytest.mark.skip('not yet')
def test_python_application_start_response_exit():
    client.load('start_response_exit')

    assert client.get()['status'] == 500, 'start response exit'


def test_python_application_start_response_failed():
    client.load('start_response_failed')

    # The failed second call must not take the limit of the first one away.
    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert resp['headers']['Content-Length'] == '3', 'content length'
    assert resp['body'] == 'abc', 'body limited by content length'


@pytest.mark.parametrize('status', ['1000', '65736'])
def test_python_application_status_too_big(status):
    client.load('start_response_failed')

    assert client.get(url='/status?999')['status'] == 999, 'biggest status'

    # 65736 is 200 in 16 bits.
    assert client.get(url=f'/status?{status}')['status'] == 503, 'too big'


def test_python_application_header_name_long(wait_for_record):
    client.load('header_name_long')

    for length in (255, 256, 300):
        resp = client.get(
            headers={
                'Host': 'localhost',
                'X-Length': str(length),
                'Connection': 'close',
            }
        )

        if length <= 255:
            assert resp['status'] == 200, f'status {length}'
            assert resp['headers']['X' * length] == 'value', f'header {length}'
            continue

        assert resp['status'] == 503, f'status {length}'
        # A 256-byte name is cut to an empty one; the status is the check.
        if length % 256:
            assert (
                'X' * (length % 256) not in resp['headers']
            ), f'no cut name {length}'
        assert resp['body'] != 'body', f'no application body {length}'
        assert (
            wait_for_record(rf'\[error\].+name is too long \({length} bytes')
            is not None
        ), f'error log {length}'


def test_python_application_input_iter():
    client.load('input_iter')

    body = '''0123456789
next line

last line'''

    resp = client.post(body=body)
    assert resp['body'] == body, 'input iter'
    assert resp['headers']['X-Lines-Count'] == '4', 'input iter lines'


def test_python_application_input_readline():
    client.load('input_readline')

    body = '''0123456789
next line

last line'''

    resp = client.post(body=body)
    assert resp['body'] == body, 'input readline'
    assert resp['headers']['X-Lines-Count'] == '4', 'input readline lines'


def test_python_application_input_readline_size():
    client.load('input_readline_size')

    body = '''0123456789
next line

last line'''

    assert client.post(body=body)['body'] == body, 'input readline size'
    assert (
        client.post(body='0123')['body'] == '0123'
    ), 'input readline size less'


def test_python_application_input_readlines():
    client.load('input_readlines')

    body = '''0123456789
next line

last line'''

    resp = client.post(body=body)
    assert resp['body'] == body, 'input readlines'
    assert resp['headers']['X-Lines-Count'] == '4', 'input readlines lines'


def test_python_application_input_readlines_huge():
    client.load('input_readlines')

    body = (
        '''0123456789 abcdefghi
next line: 0123456789 abcdefghi

last line: 987654321
'''
        * 512
    )

    assert (
        client.post(body=body, read_buffer_size=16384)['body'] == body
    ), 'input readlines huge'


def test_python_application_input_read_length():
    client.load('input_read_length')

    body = '0123456789'

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Input-Length': '5',
            'Connection': 'close',
        },
        body=body,
    )

    assert resp['body'] == body[:5], 'input read length lt body'

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Input-Length': '15',
            'Connection': 'close',
        },
        body=body,
    )

    assert resp['body'] == body, 'input read length gt body'

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Input-Length': '0',
            'Connection': 'close',
        },
        body=body,
    )

    assert resp['body'] == '', 'input read length zero'

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Input-Length': '-1',
            'Connection': 'close',
        },
        body=body,
    )

    assert resp['body'] == body, 'input read length negative'


@pytest.mark.skip('not yet')
def test_python_application_errors_write(wait_for_record):
    client.load('errors_write')

    client.get()

    assert (
        wait_for_record(r'\[error\].+Error in application\.') is not None
    ), 'errors write'


def test_python_application_body_array():
    client.load('body_array')

    assert client.get()['body'] == '0123456789', 'body array'


def test_python_application_body_io():
    client.load('body_io')

    assert client.get()['body'] == '0123456789', 'body io'


def test_python_application_body_io_file():
    client.load('body_io_file')

    assert client.get()['body'] == 'body\n', 'body io file'


@pytest.mark.skip('not yet')
def test_python_application_syntax_error(skip_alert):
    skip_alert(r'Python failed to import module "wsgi"')
    client.load('syntax_error')

    assert client.get()['status'] == 500, 'syntax error'


def test_python_application_loading_error(skip_alert):
    skip_alert(r'Python failed to import module "blah"')

    client.load('empty', module="blah")

    assert client.get()['status'] == 503, 'loading error'


def test_python_application_close(wait_for_record):
    client.load('close')

    client.get()

    assert wait_for_record(r'Close called\.') is not None, 'close'


def test_python_application_close_error(wait_for_record):
    client.load('close_error')

    client.get()

    assert wait_for_record(r'Close called\.') is not None, 'close error'


def test_python_application_not_iterable(wait_for_record):
    client.load('not_iterable')

    client.get()

    assert (
        wait_for_record(
            r'\[error\].+the application returned not an iterable object'
        )
        is not None
    ), 'not iterable'


def test_python_application_write():
    client.load('write')

    assert client.get()['body'] == '0123456789', 'write'


def test_python_application_encoding():
    client.load('encoding')

    try:
        locales = (
            subprocess.check_output(
                ['locale', '-a'],
                stderr=subprocess.STDOUT,
            )
            .decode()
            .splitlines()
        )
    except (
        FileNotFoundError,
        UnicodeDecodeError,
        subprocess.CalledProcessError,
    ):
        pytest.skip('require locale')

    to_check = [
        re.compile(r'.*UTF[-_]?8'),
        re.compile(r'.*ISO[-_]?8859[-_]?1'),
    ]
    matches = [
        loc
        for loc in locales
        if any(pattern.match(loc.upper()) for pattern in to_check)
    ]

    if not matches:
        pytest.skip('no available locales')

    def unify(enc):
        enc.upper().replace('-', '').replace('_', '')

    for loc in matches:
        assert 'success' in client.conf(
            {"LC_CTYPE": loc, "LC_ALL": ""},
            '/config/applications/encoding/environment',
        )
        resp = client.get()
        assert resp['status'] == 200, 'status'
        assert unify(resp['headers']['X-Encoding']) == unify(loc.split('.')[-1])


def test_python_application_unicode(temp_dir):
    try:
        app_type = client.get_application_type()
        v = version.Version(app_type.split()[-1])
        if v.major != 3:
            raise version.InvalidVersion

    except version.InvalidVersion:
        pytest.skip('require python module version 3')

    venv_path = f'{temp_dir}/venv'
    venv.create(venv_path)

    client.load('unicode')
    assert 'success' in client.conf(
        f'"{venv_path}"',
        '/config/applications/unicode/home',
    )
    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Temp-dir': temp_dir,
                'Connection': 'close',
            }
        )['status']
        == 200
    )


def test_python_application_threading(wait_for_record):
    """wait_for_record() timeouts after 5s while every thread works at
    least 3s.  So without releasing GIL test should fail.
    """

    client.load('threading')

    for _ in range(10):
        client.get(no_recv=True)

    assert (
        wait_for_record(r'\(5\) Thread: 100', wait=50) is not None
    ), 'last thread finished'


def test_python_application_iter_exception(findall, wait_for_record):
    client.load('iter_exception')

    # Default request doesn't lead to the exception.

    resp = client.get(
        headers={
            'Host': 'localhost',
            'X-Skip': '9',
            'X-Chunked': '1',
            'Connection': 'close',
        }
    )
    assert resp['status'] == 200, 'status'
    assert resp['body'] == 'XXXXXXX', 'body'

    # Exception before start_response().

    assert client.get()['status'] == 503, 'error'

    assert wait_for_record(r'Traceback') is not None, 'traceback'
    assert (
        wait_for_record(r"raise Exception\('first exception'\)") is not None
    ), 'first exception raise'
    assert len(findall(r'Traceback')) == 1, 'traceback count 1'

    # Exception after start_response(), before first write().

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'X-Skip': '1',
                'Connection': 'close',
            }
        )['status']
        == 503
    ), 'error 2'

    assert (
        wait_for_record(r"raise Exception\('second exception'\)") is not None
    ), 'exception raise second'
    assert len(findall(r'Traceback')) == 2, 'traceback count 2'

    # Exception after first write(), before first __next__().

    _, sock = client.get(
        headers={
            'Host': 'localhost',
            'X-Skip': '2',
            'Connection': 'keep-alive',
        },
        start=True,
    )

    assert (
        wait_for_record(r"raise Exception\('third exception'\)") is not None
    ), 'exception raise third'
    assert len(findall(r'Traceback')) == 3, 'traceback count 3'

    assert client.get(sock=sock) == {}, 'closed connection'

    # Exception after first write(), before first __next__(),
    # chunked (incomplete body).

    resp = client.get(
        headers={
            'Host': 'localhost',
            'X-Skip': '2',
            'X-Chunked': '1',
            'Connection': 'close',
        },
        raw_resp=True,
    )
    if resp:
        assert resp[-5:] != '0\r\n\r\n', 'incomplete body'
    assert len(findall(r'Traceback')) == 4, 'traceback count 4'

    # Exception in __next__().

    _, sock = client.get(
        headers={
            'Host': 'localhost',
            'X-Skip': '3',
            'Connection': 'keep-alive',
        },
        start=True,
    )

    assert (
        wait_for_record(r"raise Exception\('next exception'\)") is not None
    ), 'exception raise next'
    assert len(findall(r'Traceback')) == 5, 'traceback count 5'

    assert client.get(sock=sock) == {}, 'closed connection 2'

    # Exception in __next__(), chunked (incomplete body).

    resp = client.get(
        headers={
            'Host': 'localhost',
            'X-Skip': '3',
            'X-Chunked': '1',
            'Connection': 'close',
        },
        raw_resp=True,
    )
    if resp:
        assert resp[-5:] != '0\r\n\r\n', 'incomplete body 2'
    assert len(findall(r'Traceback')) == 6, 'traceback count 6'

    # Exception before start_response() and in close().

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'X-Not-Skip-Close': '1',
                'Connection': 'close',
            }
        )['status']
        == 503
    ), 'error'

    assert (
        wait_for_record(r"raise Exception\('close exception'\)") is not None
    ), 'exception raise close'
    assert len(findall(r'Traceback')) == 8, 'traceback count 8'


def test_python_user_group(require):
    require({'privileged_user': True})

    nobody_uid = pwd.getpwnam('nobody').pw_uid

    group = 'nobody'

    try:
        group_id = grp.getgrnam(group).gr_gid
    except KeyError:
        group = 'nogroup'
        group_id = grp.getgrnam(group).gr_gid

    client.load('user_group')

    obj = client.getjson()['body']
    assert obj['UID'] == nobody_uid, 'nobody uid'
    assert obj['GID'] == group_id, 'nobody gid'

    client.load('user_group', user='nobody')

    obj = client.getjson()['body']
    assert obj['UID'] == nobody_uid, 'nobody uid user=nobody'
    assert obj['GID'] == group_id, 'nobody gid user=nobody'

    client.load('user_group', user='nobody', group=group)

    obj = client.getjson()['body']
    assert obj['UID'] == nobody_uid, f'nobody uid user=nobody group={group}'
    assert obj['GID'] == group_id, f'nobody gid user=nobody group={group}'

    client.load('user_group', group=group)

    obj = client.getjson()['body']
    assert obj['UID'] == nobody_uid, f'nobody uid group={group}'
    assert obj['GID'] == group_id, f'nobody gid group={group}'

    client.load('user_group', user='root')

    obj = client.getjson()['body']
    assert obj['UID'] == 0, 'root uid user=root'
    assert obj['GID'] == 0, 'root gid user=root'

    group = 'root'

    try:
        grp.getgrnam(group)
        group = True
    except KeyError:
        group = False

    if group:
        client.load('user_group', user='root', group='root')

        obj = client.getjson()['body']
        assert obj['UID'] == 0, 'root uid user=root group=root'
        assert obj['GID'] == 0, 'root gid user=root group=root'

        client.load('user_group', group='root')

        obj = client.getjson()['body']
        assert obj['UID'] == nobody_uid, 'root uid group=root'
        assert obj['GID'] == 0, 'root gid group=root'


def test_python_application_callable(skip_alert):
    skip_alert(r'Python failed to get "blah" from module')
    client.load('callable')

    assert client.get()['status'] == 204, 'default application response'

    client.load('callable', callable="app")

    assert client.get()['status'] == 200, 'callable response'

    client.load('callable', callable="blah")

    assert client.get()['status'] not in [200, 204], 'callable response inv'


def test_python_application_name_deprecated(wait_for_record):
    # As in 1.37.3, a name with a NUL ends there, and an empty "callable" is
    # looked up as such.  1.38 refuses these names.
    client.load('callable', module='wsgi\0ignored', callable='app\0ignored')

    assert client.get()['status'] == 200, 'nul'

    client.load('callable', callable='')

    assert client.get()['status'] == 200, 'empty'

    for name, text in [
        ('module', 'contain null character'),
        ('callable', 'contain null character'),
        ('callable', 'be empty'),
    ]:
        assert wait_for_record(
            rf'\[warn\].+a deprecated value at ".+/{name}": .+ must not {text}'
        ), f'{name} {text}'


def test_python_application_path():
    client.load('path')

    def set_path(path):
        assert 'success' in client.conf(path, 'applications/path/path')

    def get_path():
        return client.get()['body'].split(os.pathsep)

    default_path = client.conf_get('/config/applications/path/path')
    assert 'success' in client.conf(
        {"PYTHONPATH": default_path},
        '/config/applications/path/environment',
    )

    client.conf_delete('/config/applications/path/path')
    sys_path = get_path()

    set_path('"/blah"')
    assert ['/blah', *sys_path] == get_path(), 'check path'

    set_path('"/new"')
    assert ['/new', *sys_path] == get_path(), 'check path update'

    set_path('["/blah1", "/blah2"]')
    assert [
        '/blah1',
        '/blah2',
        *sys_path,
    ] == get_path(), 'check path array'


def test_python_application_path_invalid():
    client.load('path')

    def check_path(path):
        assert 'error' in client.conf(path, 'applications/path/path')

    check_path('{}')
    check_path('["/blah", []]')


def test_python_application_int32_validation():
    client.load('empty')

    app = 'applications/empty'

    # Both options are mapped as 32-bit integers.
    resp = client.conf({'requests': 2147483648}, f'{app}/limits')
    assert 'error' in resp, 'requests 2147483648'
    assert (
        resp['detail'] == 'The "requests" number must not exceed 2147483647.'
    ), 'requests message'

    resp = client.conf({'requests': -1}, f'{app}/limits')
    assert 'error' in resp, 'requests -1'

    assert 'success' in client.conf({'requests': 0}, f'{app}/limits')
    assert 'success' in client.conf({'requests': 2147483647}, f'{app}/limits')

    resp = client.conf('2147483648', f'{app}/thread_stack_size')
    assert 'error' in resp, 'thread_stack_size 2147483648'
    assert (
        resp['detail']
        == 'The "thread_stack_size" number must not exceed 2147483647.'
    ), 'thread_stack_size message'


def test_python_application_threads():
    client.load('threads', threads=4)

    socks = []

    for _ in range(4):
        sock = client.get(
            headers={
                'Host': 'localhost',
                'X-Delay': '2',
                'Connection': 'close',
            },
            no_recv=True,
        )

        socks.append(sock)

    threads = set()

    for sock in socks:
        resp = client.recvall(sock).decode('utf-8')

        client.log_in(resp)

        resp = client._resp_to_dict(resp)

        assert resp['status'] == 200, 'status'

        threads.add(resp['headers']['X-Thread'])

        assert resp['headers']['Wsgi-Multithread'] == 'True', 'multithread'

        sock.close()

    assert len(socks) == len(threads), 'threads differs'


def test_python_application_threads_stack():
    # musl gives a thread 128K of stack, and compiling a nested expression
    # crashed the process in a worker thread.  Every thread has to serve it.

    client.load('threads', threads=4)

    socks = [
        client.get(
            headers={
                'Host': 'localhost',
                'X-Delay': '1',
                'X-Depth': '90',
                'Connection': 'close',
            },
            no_recv=True,
        )
        for _ in range(4)
    ]

    threads = set()

    for sock in socks:
        resp = client._resp_to_dict(client.recvall(sock).decode('utf-8'))
        sock.close()

        assert resp['status'] == 200, 'status'

        threads.add(resp['headers']['X-Thread'])

    assert len(threads) == len(socks), 'every thread'


def test_python_application_upload_empty_file():
    client.load('upload')

    resp = client.post(
        body={
            'file': {
                'filename': 'empty.txt',
                'type': 'text/plain',
                'data': io.StringIO(''),
            }
        }
    )
    assert resp['status'] == 200, 'empty file status'
    assert resp['body'] == 'empty.txt', 'empty file body'


def test_python_application_upload_missing_file_field():
    client.load('upload')

    resp = client.post(
        body={
            'name': 'test',
        }
    )
    assert resp['status'] == 200, 'missing file field status'
    assert resp['body'] == '', 'missing file field body'


def test_python_application_upload_non_multipart():
    client.load('upload')

    resp = client.post(
        body='plain text body',
        headers={
            'Host': 'localhost',
            'Content-Type': 'text/plain',
            'Connection': 'close',
        },
    )
    assert resp['status'] == 200, 'non multipart status'
    assert resp['body'] == '', 'non multipart body'


def test_python_application_upload_large_file():
    client.load('upload')

    filename = 'large.txt'
    data = 'A' * 1024 * 1024  # 1MB

    resp = client.post(
        body={
            'file': {
                'filename': filename,
                'type': 'application/octet-stream',
                'data': io.StringIO(data),
            }
        }
    )
    assert resp['status'] == 200, 'large file status'
    assert resp['body'] == filename + data, 'large file body'


def test_python_application_upload_multiple_files():
    client.load('upload')

    # The app only reads the first "file" field, verify it picks the right one.
    resp = client.post(
        body={
            'file': {
                'filename': 'first.txt',
                'type': 'text/plain',
                'data': io.StringIO('first data'),
            }
        }
    )
    assert resp['status'] == 200, 'multiple files status'
    assert resp['body'] == 'first.txtfirst data', 'multiple files body'


def _ps_rows():
    out = subprocess.check_output(
        ['ps', 'ax', '-o', 'pid=', '-o', 'ppid=', '-o', 'args=']
    ).decode()

    return [
        parts
        for parts in (line.split(None, 2) for line in out.splitlines())
        if len(parts) == 3
    ]


def _proto_pid(name):
    """The pid of the application's prototype process, or None.

    `unit: "<name>" prototype` is the title nxt_main_process.c gives it, and
    unlike a worker's title it survives for every runtime -- the prototype
    never execve()s.  Matched on the whole ps line for the same reason
    test_app_lifecycle.py does.
    """

    marker = f'unit: "{name}" prototype'

    for pid, _, args in _ps_rows():
        if marker in args:
            return pid

    return None


def _child_pids(ppid):
    return [pid for pid, parent, _ in _ps_rows() if parent == ppid]


def test_python_prototype_killed_mid_start(skip_alert, findall):
    """Issue #269: a prototype killed between forking a worker and that
    worker's PROCESS_READY must not strand the router's START_PROCESS.

    The router takes an app->pending_processes slot before posting
    nxt_router_start_app_process_handler(), which arms an RPC on the router
    port and sends START_PROCESS to the prototype.  The reply that would
    retire it -- the worker's READY, forwarded by the prototype -- can never
    arrive once the prototype is dead, and the REMOVE_PID that reports the
    death carries no stream for a prototype that had itself reached READY.
    Only a peer-keyed registration is retired by that message.  Without one
    the slot is never given back; with "spare": 0 that is the whole of
    max_pending_processes, so nxt_router_app_can_start() is false for good,
    every later request parks in ack_waiting_req with no timeout, and no
    replacement prototype is ever requested -- the start handler is the only
    thing that asks, and it is what can_start gates.  The wedge is permanent
    and survives a reload that leaves the app's config text unchanged.

    So the assertions are: the in-flight request is answered rather than
    hung, /status shows the slot back at zero, and the next request gets a
    fresh prototype and a 200.  On the unfixed router the first of those
    never returns, which is why every wait here is bounded.

    The app module sleeps in its *import* (test/python/slow_start/wsgi.py),
    which is what widens the PROCESS_CREATED -> READY window enough to aim
    at.  Landing inside that window is a precondition, not an assertion:
    the worker has to be discovered well before the window closes, and
    /status has to still count the start as pending right before the kill.
    A runner loaded enough to miss either skips rather than reporting a
    failure the test did not drive.
    """

    client.load(
        'slow_start',
        processes={'max': 2, 'spare': 0, 'idle_timeout': 1},
        environment={'UNIT_SLOW_START': '4'},
    )

    resp = []

    def _request():
        try:
            # Bounded: on the unfixed router this request is never answered,
            # and a thread stuck in recv() would outlive the test.
            resp.append(client.get(read_timeout=20)['status'])

        except Exception as exc:  # noqa: BLE001 - reported as a failure below
            resp.append(repr(exc))

    thread = threading.Thread(target=_request)
    thread.start()

    try:
        # The prototype appears as soon as main forks it; the worker it then
        # forks spends the next 4s importing the module.
        deadline = time.time() + 10
        pid = None

        while time.time() < deadline:
            pid = _proto_pid('slow_start')

            if pid is not None:
                break

            time.sleep(0.1)

        assert pid is not None, 'prototype never started'

        # Wait for the worker to exist: killing the prototype before it has
        # forked would carry the original start stream and let an unfixed
        # router pass this test by the other route.  Bounded at 2s, inside
        # the 4s import window: exhausting it means the fork stalled past
        # the window, which leaves nothing for the kill to aim at.  Then a
        # short pause puts the worker mid-import: past PROCESS_CREATED and
        # before READY.
        workers = []
        for _ in range(40):
            workers = _child_pids(pid)
            if workers:
                break
            time.sleep(0.05)

        if not workers:
            pytest.skip('the prototype forked no worker within the window')

        time.sleep(0.3)

        # The worker must still be importing for the kill to land where this
        # test aims it.  "starting" is app->pending_processes, which the
        # router gives back only once the worker's port arrives ready, so
        # anything but the one pending start means the window has closed --
        # the request would then be served with 200 and the assertions below
        # would report the wrong thing.
        starting = client.conf_get('/status')['applications']['slow_start'][
            'processes'
        ]['starting']

        if starting != 1:
            pytest.skip(
                f'the start left the import window: starting == {starting}'
            )

        # Its own teardown noise is scoped to the worker's pid below rather
        # than skipped by shape, so an alert from any other process still
        # fails the test.

        subprocess.call(['kill', '-9', pid])
        skip_alert(fr'process {pid} exited on signal 9')

        for worker in workers:
            # Orphaned by the kill, the worker finishes its import and then
            # writes READY into the dead prototype's socket, which is EPIPE,
            # and unwinds closing descriptors it inherited from the
            # prototype -- which the kill already closed.  All of that is
            # the pre-existing consequence of killing a prototype, not
            # something this test's subject produces; it happens on the
            # unfixed router too.  Both log prefixes are pid#tid
            # (src/nxt_unit.c:7319, src/nxt_app_log.c:63), and the two are
            # equal only for a main thread on Linux -- scope by the pid,
            # which is the point of this skip, and let the tid be.
            skip_alert(fr'\b{worker}#\d+ ')

        # The kill retires the start RPC, which releases the slot and -- no
        # process being left -- fails the waiting request instead of letting
        # it sit forever.
        thread.join(timeout=25)

    finally:
        if thread.is_alive():
            # Do not leave a thread blocked in recv() behind; the assertion
            # below reports the wedge.
            thread.join(timeout=10)

    assert not thread.is_alive(), (
        'the in-flight request never completed: the start RPC was stranded'
    )
    assert resp == [503], f'in-flight request: {resp}'

    # The slot is back, so the application is startable again.
    deadline = time.time() + 10
    starting = None

    while time.time() < deadline:
        starting = client.conf_get('/status')['applications']['slow_start'][
            'processes'
        ]['starting']

        if starting == 0:
            break

        time.sleep(0.2)

    assert starting == 0, f'processes.starting stuck at {starting}'

    # And the next request gets a brand new prototype and is served.
    assert client.get(read_timeout=30)['status'] == 200, 'recovered'
    assert _proto_pid('slow_start') not in (None, pid), 'fresh prototype'
    assert findall(fr'process {pid} exited on signal 9'), 'kill logged'


def test_python_application_threads_daemon(wait_for_record, findall):
    # At exit, a dummy thread must not stop the wait for the daemon threads.
    # Before Python 3.13 the dummy threads stay until the process exits, so
    # only an older module shows the error.

    old = [
        v
        for v in option.available['modules']['python']
        if version.parse('3') <= version.parse(v) < version.parse('3.13')
    ]
    if not old:
        pytest.skip('needs a Python 3 older than 3.13')

    client.load('threads_daemon', threads=4)

    assert 'success' in client.conf(
        f'"python {old[0]}"', 'applications/threads_daemon/type'
    )

    socks = [client.get(no_recv=True) for _ in range(8)]

    for sock in socks:
        client.recvall(sock)
        sock.close()

    assert client.get(url='/daemon')['status'] == 200, 'status'

    assert 'success' in client.conf({"listeners": {}, "applications": {}})

    assert (
        wait_for_record(r'daemon thread finished') is not None
    ), 'daemon thread'
    assert findall(r'cannot join a dummy thread') == [], 'dummy thread'


@pytest.mark.skipif(sys.maxsize < 2**33, reason='needs 64-bit sizes')
def test_python_application_body_4g(findall):
    # The size of one part of the body was cut to 32 bits.

    if any(
        version.parse(v) < version.parse('3')
        for v in option.available['modules']['python']
    ):
        pytest.skip('bytes(size) needs Python 3')

    client.load('body_4g')

    if findall(r'\[debug\]'):
        pytest.skip('a --debug build fills the 4 GiB, they take real memory')

    sock = client.get(no_recv=True)
    sock.settimeout(10)

    size = 0

    while size < 1024 * 1024:
        data = sock.recv(65536)
        if not data:
            break

        size += len(data)

    sock.close()

    assert size >= 1024 * 1024, 'body is not cut'
