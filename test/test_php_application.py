import getpass
import os
import re
import shutil
import signal
import time
from pathlib import Path

import pytest

from unit.applications.lang.php import ApplicationPHP
from unit import port as port_map
from unit.option import option

prerequisites = {'modules': {'php': 'all'}}

client = ApplicationPHP()


def before_disable_functions():
    body = client.get()['body']

    assert re.search(r'time: \d+', body), 'disable_functions before time'
    assert re.search(r'exec: \/\w+', body), 'disable_functions before exec'


def check_opcache():
    resp = client.get()
    assert resp['status'] == 200, 'status'

    headers = resp['headers']
    if 'X-OPcache' in headers and headers['X-OPcache'] == '-1':
        pytest.skip('opcache is not supported')

    return resp


def run_php_application_cwd_root_tests():
    assert 'success' in client.conf_delete('applications/cwd/working_directory')

    script_cwd = f'{option.test_dir}/php/cwd'

    resp = client.get()
    assert resp['status'] == 200, 'status ok'
    assert resp['body'] == script_cwd, 'default cwd'

    assert 'success' in client.conf(
        f'"{option.test_dir}"',
        'applications/cwd/working_directory',
    )

    resp = client.get()
    assert resp['status'] == 200, 'status ok'
    assert resp['body'] == script_cwd, 'wdir cwd'

    resp = client.get(url='/?chdir=/')
    assert resp['status'] == 200, 'status ok'
    assert resp['body'] == '/', 'cwd after chdir'

    # cwd must be restored

    resp = client.get()
    assert resp['status'] == 200, 'status ok'
    assert resp['body'] == script_cwd, 'cwd restored'

    resp = client.get(url='/subdir/')
    assert resp['body'] == f'{script_cwd}/subdir', 'cwd subdir'


def run_php_application_cwd_script_tests():
    client.load('cwd')

    script_cwd = f'{option.test_dir}/php/cwd'

    assert 'success' in client.conf_delete('applications/cwd/working_directory')

    assert 'success' in client.conf('"index.php"', 'applications/cwd/script')

    assert client.get()['body'] == script_cwd, 'default cwd'

    assert client.get(url='/?chdir=/')['body'] == '/', 'cwd after chdir'

    # cwd must be restored
    assert client.get()['body'] == script_cwd, 'cwd restored'


def set_opcache(app, val):
    assert 'success' in client.conf(
        {"admin": {"opcache.enable": val, "opcache.enable_cli": val}},
        f'applications/{app}/options',
    )

    r = check_opcache()
    assert r['headers']['X-OPcache'] == val, 'opcache value'


def set_preload(preload):
    Path(f'{option.temp_dir}/php.ini').write_text(
        f"""opcache.preload = {option.test_dir}/php/opcache/preload\
/{preload}
opcache.preload_user = {option.user or getpass.getuser()}
""",
        encoding='utf-8',
    )

    assert 'success' in client.conf(
        {"file": f"{option.temp_dir}/php.ini"},
        'applications/opcache/options',
    )


def test_php_application_variables(date_to_sec_epoch, sec_epoch):
    client.load('variables')

    body = 'Test body string.'

    resp = client.post(
        headers={
            'Host': 'localhost',
            'Content-Type': 'text/html',
            'Custom-Header': 'blah',
            'Connection': 'close',
        },
        body=body,
        url='/index.php/blah?var=val',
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

    if 'X-Powered-By' in headers:
        headers.pop('X-Powered-By')

    headers.pop('Content-type')
    assert headers == {
        'Connection': 'close',
        'Content-Length': str(len(body)),
        'Request-Method': 'POST',
        'Path-Info': '/blah',
        'Request-Uri': '/index.php/blah?var=val',
        'Http-Host': 'localhost',
        'Server-Protocol': 'HTTP/1.1',
        'Custom-Header': 'blah',
    }, 'headers'
    assert resp['body'] == body, 'body'


def test_php_application_query_string():
    client.load('query_string')

    resp = client.get(url='/?var1=val1&var2=val2')

    assert resp['status'] == 200, 'query string status'
    assert (
        resp['headers']['Query-String'] == 'var1=val1&var2=val2'
    ), 'query string'
    assert resp['headers']['Request-Uri'] == '/?var1=val1&var2=val2'
    assert resp['headers']['Unit-Rewritten-Path'] == ''


def test_php_application_query_string_empty():
    client.load('query_string')

    resp = client.get(url='/?')

    assert resp['status'] == 200, 'query string empty status'
    assert resp['headers']['Query-String'] == '', 'query string empty'
    assert resp['headers']['Request-Uri'] == '/?'
    assert resp['headers']['Unit-Rewritten-Path'] == ''


def test_php_application_query_string_rewrite():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "action": {
                        "rewrite": "/new",
                        "pass": "applications/query_string",
                    },
                },
            ],
            "applications": {
                "query_string": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "root": f"{option.test_dir}/php/query_string",
                    "script": "index.php",
                }
            },
        },
    )

    resp = client.get(url='/old')
    assert resp['status'] == 200
    assert resp['headers']['Query-String'] == ''
    assert resp['headers']['Request-Uri'] == '/old'
    assert resp['headers']['Unit-Rewritten-Path'] == '/new'

    resp = client.get(url='/old?arg=val')
    assert resp['status'] == 200
    assert resp['headers']['Query-String'] == 'arg=val'
    assert resp['headers']['Request-Uri'] == '/old?arg=val'
    assert resp['headers']['Unit-Rewritten-Path'] == '/new'


@pytest.mark.parametrize(
    'url',
    [
        '/',
        '/?x=1',
        '/index.php',
        '/index.php/info?a=1',
        '/.well-known/acme-challenge/token',
        '/.hidden/',
        '/.env',
        '/.env?x=1',
        '/a/.b/c',
        '/x/.y/z',
    ],
)
def test_php_application_rewritten_path_verbatim(url):
    client.load('rewritten_path')
    assert 'success' in client.conf(
        '"index.php"', 'applications/rewritten_path/script',
    )

    resp = client.getjson(url=url)
    assert resp['status'] == 200
    data = resp['body']

    # The target already equals its decoded, normalized path and was not
    # rewritten, so no UNIT_REWRITTEN_PATH is registered.
    assert data['present'] is False
    assert data['path'] is None
    assert data['request_uri'] == url


@pytest.mark.parametrize(
    'url, path, query',
    [
        ('/a%20b?x=1', '/a b', 'x=1'),
        ('/a/b/../c', '/a/c', ''),
        ('/a/%2e%2e/c', '/c', ''),
        ('//a//b/./c', '/a/b/c', ''),
        ('/a%2Fb', '/a/b', ''),
        ('/%6Eew', '/new', ''),
        ('/a%3Fb%23c?x=%2F', '/a?b#c', 'x=%2F'),
        ('/%E4%B8%AD', '/中', ''),
    ],
)
def test_php_application_rewritten_path_normalized(url, path, query):
    client.load('rewritten_path')
    assert 'success' in client.conf(
        '"index.php"', 'applications/rewritten_path/script',
    )

    resp = client.getjson(url=url)
    assert resp['status'] == 200
    data = resp['body']

    # The decoded, normalized path differs from the target's path, so PHP
    # sees that path in UNIT_REWRITTEN_PATH even without a route rewrite.
    assert data['present'] is True
    assert data['path'] == path
    assert data['request_uri'] == url
    assert data['query'] == query


@pytest.mark.parametrize(
    'rewrite, url, path',
    [
        ('/new', '/old?x=1', '/new'),
        ('/new?discarded', '/old?x=1', '/new'),
        ('/a%20b//c/../d', '/old?x=1', '/a b/d'),
        ('/new$uri', '/old?x=1', '/new/old'),
        ('/new$uri', '/a%20b?x=1', '/new/a b'),
        ('/old', '/old?x=1', '/old'),
        # The rewritten path is decoded and normalized like any request path.
        ('/a%20b', '/old?x=1', '/a b'),
        ('/a/b/../c', '/old?x=1', '/a/c'),
        ('//x//y', '/old?x=1', '/x/y'),
    ],
)
def test_php_application_rewritten_path_rewrite(rewrite, url, path):
    client.load('rewritten_path')
    assert 'success' in client.conf(
        '"index.php"', 'applications/rewritten_path/script',
    )
    assert 'success' in client.conf(
        [{'action': {
            'rewrite': rewrite,
            'pass': 'applications/rewritten_path',
        }}],
        'routes',
    )
    assert 'success' in client.conf('"routes"', 'listeners/*:8080/pass')

    resp = client.getjson(url=url)
    assert resp['status'] == 200
    data = resp['body']
    assert data['present'] is True
    assert data['path'] == path
    assert data['request_uri'] == url
    assert data['query'] == 'x=1'


def test_php_application_rewritten_path_multiple_rewrites():
    client.load('rewritten_path')
    assert 'success' in client.conf(
        '"index.php"', 'applications/rewritten_path/script',
    )
    assert 'success' in client.conf(
        {
            'first': [{'action': {
                'rewrite': '/mid', 'pass': 'routes/second',
            }}],
            'second': [{'action': {
                'rewrite': '/final$uri',
                'pass': 'applications/rewritten_path',
            }}],
        },
        'routes',
    )
    assert 'success' in client.conf('"routes/first"', 'listeners/*:8080/pass')

    resp = client.getjson(url='/old?x=1')
    assert resp['status'] == 200
    assert resp['body']['present'] is True
    assert resp['body']['path'] == '/final/mid'
    assert resp['body']['request_uri'] == '/old?x=1'
    assert resp['body']['query'] == 'x=1'


def test_php_application_rewritten_path_path_info():
    client.load('rewritten_path')
    assert 'success' in client.conf(
        [{'action': {
            'rewrite': '/index.php/a%20b',
            'pass': 'applications/rewritten_path',
        }}],
        'routes',
    )
    assert 'success' in client.conf('"routes"', 'listeners/*:8080/pass')

    resp = client.getjson(url='/start?x=1')
    assert resp['status'] == 200
    data = resp['body']
    assert data['present'] is True
    assert data['path'] == '/index.php/a b'
    assert data['path_info'] == '/a b'
    assert data['php_self'] == '/index.php/a b'
    assert data['request_uri'] == '/start?x=1'


def test_php_application_rewritten_path_filter_input():
    client.load('rewritten_path')
    assert 'success' in client.conf(
        [{'action': {
            'rewrite': '/index.php/a%20b',
            'pass': 'applications/rewritten_path',
        }}],
        'routes',
    )
    assert 'success' in client.conf('"routes"', 'listeners/*:8080/pass')

    resp = client.getjson(url='/start?x=1')
    assert resp['status'] == 200
    data = resp['body']
    if not data['filter_available']:
        pytest.skip('filter extension is not loaded')

    # UNIT_REWRITTEN_PATH is registered like SCRIPT_NAME and DOCUMENT_ROOT,
    # with its interned key and without the INPUT_SERVER filter, so it is in
    # $_SERVER but not reachable through filter_input(INPUT_SERVER, ...).
    # REQUEST_URI still goes through the filter, so it stays reachable.
    assert data['present'] is True
    assert data['path'] == '/index.php/a b'
    assert data['filter_path'] is None
    assert data['filter_request_uri'] == '/start?x=1'


def test_php_application_rewritten_path_worker_reuse():
    client.load('rewritten_path', processes=1)
    assert 'success' in client.conf(
        '"index.php"', 'applications/rewritten_path/script',
    )
    assert 'success' in client.conf(
        [
            {
                'match': {'uri': '/old'},
                'action': {
                    'rewrite': '/new', 'pass': 'applications/rewritten_path',
                },
            },
            {'action': {'pass': 'applications/rewritten_path'}},
        ],
        'routes',
    )
    assert 'success' in client.conf('"routes"', 'listeners/*:8080/pass')

    # The worker is reused across requests whose path is rewritten (/old),
    # left verbatim (/plain) or only normalized (/a%20b).  A request must not
    # inherit the previous one's value, and the client's own
    # Unit-Rewritten-Path header only ever reaches PHP prefixed as
    # HTTP_UNIT_REWRITTEN_PATH.
    cases = [
        ('/old', '/new'),
        ('/plain', None),
        ('/a%20b', '/a b'),
        ('/old', '/new'),
    ]

    for url, path in cases:
        resp = client.getjson(
            url=url,
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Unit-Rewritten-Path': '/spoofed',
            },
        )
        assert resp['status'] == 200
        data = resp['body']
        assert data['present'] is (path is not None)
        assert data['path'] == path
        assert data['request_uri'] == url
        assert data['http_path'] == '/spoofed'


def test_php_application_fastcgi_finish_request(findall, unit_pid):
    client.load('fastcgi_finish_request')

    assert 'success' in client.conf(
        {"admin": {"auto_globals_jit": "1"}},
        'applications/fastcgi_finish_request/options',
    )

    assert client.get()['body'] == '0123'

    os.kill(unit_pid, signal.SIGUSR1)

    errs = findall(r'Error in fastcgi_finish_request')

    assert len(errs) == 0, 'no error'


def test_php_application_fastcgi_finish_request_2(findall, unit_pid):
    client.load('fastcgi_finish_request')

    assert 'success' in client.conf(
        {"admin": {"auto_globals_jit": "1"}},
        'applications/fastcgi_finish_request/options',
    )

    resp = client.get(url='/?skip')
    assert resp['status'] == 200
    assert resp['body'] == ''

    os.kill(unit_pid, signal.SIGUSR1)

    errs = findall(r'Error in fastcgi_finish_request')

    assert len(errs) == 0, 'no error'


def get_flushed(method, url, **kwargs):
    # The "flush" app waits for a file after flush().  What arrives before
    # the test creates the file is what flush() sent.  Then read the rest of
    # the response.
    until = Path(f'{option.temp_dir}/flush_until')
    until.unlink(missing_ok=True)

    sock = client.http(method, url=f'{url}until={until}', no_recv=True, **kwargs)
    sock.settimeout(10)

    early = b''

    try:
        while b'\r\n\r\n' not in early:
            part = sock.recv(4096)
            if not part:
                break

            early += part

    except TimeoutError:
        pass

    early += client.recvall(sock, read_timeout=0.2)
    early = early.decode()

    until.touch()

    rest = client.recvall(sock).decode()
    sock.close()

    resp = client._resp_to_dict(early + rest)

    if resp['headers'].get('Transfer-Encoding') == 'chunked':
        resp['body'] = client._parse_chunked_body(resp['body']).decode()

    return early, resp


def test_php_application_flush_headers():
    client.load('flush', options={'admin': {'output_buffering': '0'}})

    resp = client.get()
    assert resp['status'] == 200, 'start the application'
    assert resp['headers']['X-OB-Level'] == '0', 'no output buffer'

    early, resp = get_flushed('GET', '/?')

    assert resp['status'] == 200
    assert resp['body'] == 'part2;headers_sent=true;part3;', 'headers_sent()'
    assert early.startswith('HTTP/1.1 200 OK\r\n'), 'status line before the wait'
    assert 'X-Flush: 1\r\n' in early, 'headers before the wait'
    assert 'Transfer-Encoding: chunked\r\n' in early, 'chunked'
    assert early.endswith('\r\n\r\n'), 'header end before the wait'
    assert 'part2' not in early, 'no body before the wait'

    # A response to HTTP/1.0 is not chunked.  The connection close ends
    # its body.
    early, resp = get_flushed('GET', '/?', http_10=True)

    assert resp['body'] == 'part2;headers_sent=true;part3;', 'HTTP/1.0 body'
    assert early.startswith('HTTP/1.1 200 OK\r\n'), 'HTTP/1.0 status line'
    assert 'X-Flush: 1\r\n' in early, 'HTTP/1.0 headers'
    assert early.endswith('\r\n\r\n'), 'HTTP/1.0 header end'

    early, resp = get_flushed('HEAD', '/?')

    assert resp['status'] == 200
    assert resp['headers']['X-Flush'] == '1'
    assert resp['body'] == '', 'HEAD body'
    assert early.startswith('HTTP/1.1 200 OK\r\n'), 'HEAD status line'
    assert early.endswith('\r\n\r\n'), 'HEAD header end'


def test_php_application_flush_output_buffering():
    client.load('flush', options={'admin': {'output_buffering': '4096'}})

    resp = client.get()
    assert resp['status'] == 200, 'start the application'
    assert resp['headers']['X-OB-Level'] == '1', 'output buffer'

    early, resp = get_flushed('GET', '/?part1&')

    assert resp['status'] == 200
    assert (
        resp['body'] == 'part1;part2;headers_sent=true;part3;'
    ), 'headers_sent()'
    assert early.startswith('HTTP/1.1 200 OK\r\n'), 'status line before the wait'
    assert 'X-Flush: 1\r\n' in early, 'headers before the wait'

    # flush() does not empty the output buffers of PHP, as in mod_php.
    # ob_flush() does that.  So only the header comes before the wait.
    assert early.endswith('\r\n\r\n'), 'header end before the wait'
    assert 'part1' not in early, 'part1 stays in the output buffer'


def test_php_application_flush_after_finish(findall, wait_for_record):
    # fastcgi_finish_request() ends the response and leaves the context
    # without a request.  The script then calls flush() twice.
    client.load('flush_after_finish')

    resp = client.get()
    assert resp['status'] == 200
    # The client parses the chunked body, so a cut body fails here.
    assert resp['headers']['Transfer-Encoding'] == 'chunked'
    assert resp['body'] == 'before;', 'only the output before the finish'

    pid = resp['headers']['X-Pid']

    # The worker is busy until the script ends.  Then it serves the next
    # request.
    resp = client.get()
    assert resp['status'] == 200
    assert resp['body'] == 'before;', 'second request'

    assert findall(r'.+\[alert\].+') == [], 'no alert'
    assert resp['headers']['X-Pid'] == pid, 'the same process'

    assert (
        wait_for_record(r'php message: flush after finish: done') is not None
    ), 'the script ran past flush()'
    assert findall(r'Error in fastcgi_finish_request') == []


def test_php_application_query_string_absent():
    client.load('query_string')

    resp = client.get()

    assert resp['status'] == 200, 'query string absent status'
    assert resp['headers']['Query-String'] == '', 'query string absent'
    assert resp['headers']['Request-Uri'] == '/'
    assert resp['headers']['Unit-Rewritten-Path'] == ''


def test_php_application_phpinfo():
    client.load('phpinfo')

    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert resp['body'] != '', 'body not empty'


def test_php_application_header_status():
    client.load('header')

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'X-Header': 'HTTP/1.1 404 Not Found',
            }
        )['status']
        == 404
    ), 'status'

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'X-Header': 'http/1.1 404 Not Found',
            }
        )['status']
        == 404
    ), 'status case insensitive'

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'X-Header': 'HTTP/ 404 Not Found',
            }
        )['status']
        == 404
    ), 'status version empty'


def test_php_application_404():
    client.load('404')

    resp = client.get()

    assert resp['status'] == 404, '404 status'
    assert re.search(r'<title>404 Not Found</title>', resp['body']), '404 body'


def test_php_application_keepalive_body():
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
        read_timeout=5,
        framed=True,
    )

    assert resp['body'] == body, 'keep-alive 1'

    body = '0123456789'
    resp = client.post(sock=sock, body=body)

    assert resp['body'] == body, 'keep-alive 2'


def test_php_application_conditional():
    client.load('conditional')

    assert re.search(r'True', client.get()['body']), 'conditional true'
    assert re.search(r'False', client.post()['body']), 'conditional false'


def test_php_application_get_variables():
    client.load('get_variables')

    resp = client.get(url='/?var1=val1&var2=&var3')
    assert resp['headers']['X-Var-1'] == 'val1', 'GET variables'
    assert resp['headers']['X-Var-2'] == '', 'GET variables 2'
    assert resp['headers']['X-Var-3'] == '', 'GET variables 3'
    assert resp['headers']['X-Var-4'] == 'not set', 'GET variables 4'


def test_php_application_get_variables_fragment():
    # A raw "#" starts the fragment.  $_GET ends before it.
    client.load('get_variables')

    resp = client.get(url='/?var1=val1#frag')
    assert resp['headers']['X-Var-1'] == 'val1', 'GET variables'


def test_php_application_post_variables():
    client.load('post_variables')

    resp = client.post(
        headers={
            'Content-Type': 'application/x-www-form-urlencoded',
            'Host': 'localhost',
            'Connection': 'close',
        },
        body='var1=val1&var2=',
    )
    assert resp['headers']['X-Var-1'] == 'val1', 'POST variables'
    assert resp['headers']['X-Var-2'] == '', 'POST variables 2'
    assert resp['headers']['X-Var-3'] == 'not set', 'POST variables 3'


def test_php_application_cookies():
    client.load('cookies')

    resp = client.get(
        headers={
            'Cookie': 'var=val; var2=val2',
            'Host': 'localhost',
            'Connection': 'close',
        }
    )

    assert resp['headers']['X-Cookie-1'] == 'val', 'cookie'
    assert resp['headers']['X-Cookie-2'] == 'val2', 'cookie'


def test_php_application_ini_precision():
    client.load('ini_precision')

    assert client.get()['headers']['X-Precision'] != '4', 'ini value default'

    assert 'success' in client.conf(
        {"file": "ini/php.ini"}, 'applications/ini_precision/options'
    )

    assert (
        client.get()['headers']['X-File']
        == f'{option.test_dir}/php/ini_precision/ini/php.ini'
    ), 'ini file'
    assert client.get()['headers']['X-Precision'] == '4', 'ini value'


@pytest.mark.skip('not yet')
def test_php_application_ini_admin_user():
    client.load('ini_precision')

    assert 'error' in client.conf(
        {"user": {"precision": "4"}, "admin": {"precision": "5"}},
        'applications/ini_precision/options',
    ), 'ini admin user'


def test_php_application_ini_admin():
    client.load('ini_precision')

    assert 'success' in client.conf(
        {"file": "ini/php.ini", "admin": {"precision": "5"}},
        'applications/ini_precision/options',
    )

    assert (
        client.get()['headers']['X-File']
        == f'{option.test_dir}/php/ini_precision/ini/php.ini'
    ), 'ini file'
    assert client.get()['headers']['X-Precision'] == '5', 'ini value admin'


def test_php_application_ini_user():
    client.load('ini_precision')

    assert 'success' in client.conf(
        {"file": "ini/php.ini", "user": {"precision": "5"}},
        'applications/ini_precision/options',
    )

    assert (
        client.get()['headers']['X-File']
        == f'{option.test_dir}/php/ini_precision/ini/php.ini'
    ), 'ini file'
    assert client.get()['headers']['X-Precision'] == '5', 'ini value user'


def test_php_application_ini_user_2():
    client.load('ini_precision')

    assert 'success' in client.conf(
        {"file": "ini/php.ini"}, 'applications/ini_precision/options'
    )

    assert client.get()['headers']['X-Precision'] == '4', 'ini user file'

    assert 'success' in client.conf(
        {"precision": "5"}, 'applications/ini_precision/options/user'
    )

    assert client.get()['headers']['X-Precision'] == '5', 'ini value user'


def test_php_application_ini_set_admin():
    client.load('ini_precision')

    assert 'success' in client.conf(
        {"admin": {"precision": "5"}}, 'applications/ini_precision/options'
    )

    assert (
        client.get(url='/?precision=6')['headers']['X-Precision'] == '5'
    ), 'ini set admin'


def test_php_application_ini_admin_hardening():
    client.load('ini_admin')

    headers = client.get()['headers']

    if headers['X-Session'] != '1':
        pytest.skip('session extension is not loaded')

    # The defaults depend on the PHP version (8.3.37, 8.4.28, 8.5.13 and
    # 8.6.0 turn upload progress off; 8.6.0 turns strict mode and httponly
    # on), and a hardened php.ini can set them too.  So set the opposite
    # baseline here; then the admin values below must change something.
    assert 'success' in client.conf(
        {
            "admin": {
                "session.upload_progress.enabled": "1",
                "session.use_strict_mode": "0",
                "session.cookie_httponly": "0",
            },
            "user": {"session.cookie_samesite": ""},
        },
        'applications/ini_admin/options',
    )

    headers = client.get()['headers']

    assert headers['X-Upload-Progress'] == '1', 'upload progress baseline'
    assert headers['X-Strict-Mode'] == '0', 'strict mode baseline'
    assert headers['X-Cookie-Httponly'] == '0', 'httponly baseline'
    assert headers['X-Cookie-Samesite'] == '', 'samesite baseline'

    admin = {
        "session.upload_progress.enabled": "0",
        "max_file_uploads": "5",
        "max_input_vars": "500",
        "post_max_size": "2M",
        "memory_limit": "64M",
        "session.use_strict_mode": "1",
        "session.cookie_httponly": "1",
    }

    if headers['X-Max-Multipart'] != 'false':
        admin["max_multipart_body_parts"] = "100"

    assert 'success' in client.conf(
        {"admin": admin, "user": {"session.cookie_samesite": "Lax"}},
        'applications/ini_admin/options',
    )

    headers = client.get(url='/?memory_limit=512M')['headers']

    assert headers['X-Upload-Progress'] == '0', 'upload progress admin'
    assert headers['X-Max-File-Uploads'] == '5', 'max_file_uploads admin'
    assert headers['X-Max-Input-Vars'] == '500', 'max_input_vars admin'
    assert headers['X-Post-Max-Size'] == '2M', 'post_max_size admin'
    assert headers['X-Memory-Limit'] == '64M', 'ini_set cannot raise admin'
    assert headers['X-Strict-Mode'] == '1', 'strict mode admin'
    assert headers['X-Cookie-Httponly'] == '1', 'httponly admin'
    assert headers['X-Cookie-Samesite'] == 'Lax', 'samesite user'

    if "max_multipart_body_parts" in admin:
        assert headers['X-Max-Multipart'] == "'100'", 'multipart parts admin'


def test_php_application_ini_set_user():
    client.load('ini_precision')

    assert 'success' in client.conf(
        {"user": {"precision": "5"}}, 'applications/ini_precision/options'
    )

    assert (
        client.get(url='/?precision=6')['headers']['X-Precision'] == '6'
    ), 'ini set user'


def test_php_application_ini_repeat():
    client.load('ini_precision')

    assert 'success' in client.conf(
        {"user": {"precision": "5"}}, 'applications/ini_precision/options'
    )

    assert client.get()['headers']['X-Precision'] == '5', 'ini value'

    assert client.get()['headers']['X-Precision'] == '5', 'ini value repeat'


def test_php_application_disable_functions_exec():
    client.load('time_exec')

    before_disable_functions()

    assert 'success' in client.conf(
        {"admin": {"disable_functions": "exec"}},
        'applications/time_exec/options',
    )

    body = client.get()['body']

    assert re.search(r'time: \d+', body), 'disable_functions time'
    assert not re.search(r'exec: \/\w+', body), 'disable_functions exec'


def test_php_application_disable_functions_comma():
    client.load('time_exec')

    before_disable_functions()

    assert 'success' in client.conf(
        {"admin": {"disable_functions": "exec,time"}},
        'applications/time_exec/options',
    )

    body = client.get()['body']

    assert not re.search(r'time: \d+', body), 'disable_functions comma time'
    assert not re.search(r'exec: \/\w+', body), 'disable_functions comma exec'


def test_php_application_auth():
    client.load('auth')

    resp = client.get()
    assert resp['status'] == 200, 'status'
    assert resp['headers']['X-Digest'] == 'not set', 'digest'
    assert resp['headers']['X-User'] == 'not set', 'user'
    assert resp['headers']['X-Password'] == 'not set', 'password'

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Authorization': 'Basic dXNlcjpwYXNzd29yZA==',
            'Connection': 'close',
        }
    )
    assert resp['status'] == 200, 'basic status'
    assert resp['headers']['X-Digest'] == 'not set', 'basic digest'
    assert resp['headers']['X-User'] == 'user', 'basic user'
    assert resp['headers']['X-Password'] == 'password', 'basic password'

    resp = client.get(
        headers={
            'Host': 'localhost',
            'Authorization': 'Digest username="blah", realm="", uri="/"',
            'Connection': 'close',
        }
    )
    assert resp['status'] == 200, 'digest status'
    assert (
        resp['headers']['X-Digest'] == 'username="blah", realm="", uri="/"'
    ), 'digest digest'
    assert resp['headers']['X-User'] == 'not set', 'digest user'
    assert resp['headers']['X-Password'] == 'not set', 'digest password'


def test_php_application_auth_invalid():
    client.load('auth')

    def check_auth(auth):
        resp = client.get(
            headers={
                'Host': 'localhost',
                'Authorization': auth,
                'Connection': 'close',
            }
        )

        assert resp['status'] == 200, 'status'
        assert resp['headers']['X-Digest'] == 'not set', 'Digest'
        assert resp['headers']['X-User'] == 'not set', 'User'
        assert resp['headers']['X-Password'] == 'not set', 'Password'

    check_auth('Basic dXN%cjpwYXNzd29yZA==')
    check_auth('Basic XNlcjpwYXNzd29yZA==')
    check_auth('Basic DdXNlcjpwYXNzd29yZA==')
    check_auth('Basic blah')
    check_auth('Basic')
    check_auth('Digest')
    check_auth('blah')


def test_php_application_disable_functions_space():
    client.load('time_exec')

    before_disable_functions()

    assert 'success' in client.conf(
        {"admin": {"disable_functions": "exec time"}},
        'applications/time_exec/options',
    )

    body = client.get()['body']

    assert not re.search(r'time: \d+', body), 'disable_functions space time'
    assert not re.search(r'exec: \/\w+', body), 'disable_functions space exec'


def test_php_application_disable_functions_user():
    client.load('time_exec')

    before_disable_functions()

    assert 'success' in client.conf(
        {"user": {"disable_functions": "exec"}},
        'applications/time_exec/options',
    )

    body = client.get()['body']

    assert re.search(r'time: \d+', body), 'disable_functions user time'
    assert not re.search(r'exec: \/\w+', body), 'disable_functions user exec'


def test_php_application_disable_functions_nonexistent():
    client.load('time_exec')

    before_disable_functions()

    assert 'success' in client.conf(
        {"admin": {"disable_functions": "blah"}},
        'applications/time_exec/options',
    )

    body = client.get()['body']

    assert re.search(r'time: \d+', body), 'disable_functions nonexistent time'
    assert re.search(r'exec: \/\w+', body), 'disable_functions nonexistent exec'


def test_php_application_disable_classes():
    versions = option.available['modules'].get('php', [])
    if versions and versions[0].split('.')[:2] >= ['8', '5']:
        pytest.skip('disable_classes removed in PHP 8.5')

    client.load('date_time')

    assert re.search(r'012345', client.get()['body']), 'disable_classes before'

    assert 'success' in client.conf(
        {"admin": {"disable_classes": "DateTime"}},
        'applications/date_time/options',
    )

    assert not re.search(
        r'012345', client.get()['body']
    ), 'disable_classes before'


def test_php_application_disable_classes_user():
    versions = option.available['modules'].get('php', [])
    if versions and versions[0].split('.')[:2] >= ['8', '5']:
        pytest.skip('disable_classes removed in PHP 8.5')

    client.load('date_time')

    assert re.search(r'012345', client.get()['body']), 'disable_classes before'

    assert 'success' in client.conf(
        {"user": {"disable_classes": "DateTime"}},
        'applications/date_time/options',
    )

    assert not re.search(
        r'012345', client.get()['body']
    ), 'disable_classes before'


def test_php_application_error_log(findall, wait_for_record):
    client.load('error_log')

    assert client.get()['status'] == 200, 'status'

    time.sleep(1)

    assert client.get()['status'] == 200, 'status 2'

    pattern = r'\d{4}\/\d\d\/\d\d\s\d\d:.+\[notice\].+Error in application'

    assert wait_for_record(pattern) is not None, 'errors print'

    errs = findall(pattern)

    assert len(errs) == 2, 'error_log count'

    date = errs[0].split('[')[0]
    date2 = errs[1].split('[')[0]
    assert date != date2, 'date diff'


def test_php_application_script():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/script"}},
            "applications": {
                "script": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "root": f"{option.test_dir}/php/script",
                    "script": "phpinfo.php",
                }
            },
        }
    ), 'configure script'

    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert resp['body'] != '', 'body not empty'


def php_script_conf(root, script):
    return client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/script"}},
            "applications": {
                "script": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "root": root,
                    "script": script,
                }
            },
        }
    )


def php_script_tree(temp_dir):
    Path(f'{temp_dir}/app/sub').mkdir(parents=True)
    Path(f'{temp_dir}/app2').mkdir()

    for path in ('app/sub', 'app2'):
        Path(f'{temp_dir}/{path}/index.php').write_text(
            '<?php echo $_SERVER["SCRIPT_NAME"]; ?>', encoding='utf-8'
        )


def test_php_application_script_under_root(temp_dir):
    php_script_tree(temp_dir)

    assert 'success' in php_script_conf(f'{temp_dir}/app', 'sub/index.php')

    resp = client.get()
    assert resp['status'] == 200, 'script in a subdirectory of the root'
    assert resp['body'] == '/sub/index.php', 'SCRIPT_NAME'

    # The root "/" is trimmed to an empty string, and every absolute path is
    # under it.  The script is appended to the root, so it can be absolute.
    script = os.path.realpath(f'{temp_dir}/app/sub/index.php')

    assert 'success' in php_script_conf('/', script)

    resp = client.get()
    assert resp['status'] == 200, 'script under the root "/"'
    assert resp['body'] == script, 'SCRIPT_NAME under the root "/"'


def test_php_application_script_outside_root(
    temp_dir, skip_alert, wait_for_record
):
    skip_alert(r'script is not under php root')
    php_script_tree(temp_dir)

    # "<temp_dir>/app2" starts with the bytes of "<temp_dir>/app", but it is
    # a sibling directory, not a subdirectory.
    assert 'success' in php_script_conf(
        f'{temp_dir}/app', '../app2/index.php'
    )

    assert client.get()['status'] == 503, 'script in a sibling directory'
    assert (
        wait_for_record(r'script is not under php root') is not None
    ), 'sibling directory alert'


def test_php_application_script_is_root(
    temp_dir, skip_alert, wait_for_record
):
    skip_alert(r'script is not under php root')
    php_script_tree(temp_dir)

    assert 'success' in php_script_conf(f'{temp_dir}/app', '.')

    assert client.get()['status'] == 503, 'script is the root directory'
    assert (
        wait_for_record(r'script is not under php root') is not None
    ), 'root directory alert'


def test_php_application_index_default():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/phpinfo"}},
            "applications": {
                "phpinfo": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "root": f"{option.test_dir}/php/phpinfo",
                }
            },
        }
    ), 'configure index default'

    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert resp['body'] != '', 'body not empty'


def test_php_application_trailing_slash(temp_dir):
    new_root = f'{temp_dir}/php-root'

    Path(f'{new_root}/path').mkdir(parents=True)
    Path(f'{new_root}/path/index.php').write_text(
        '<?php echo "OK\n"; ?>', encoding='utf-8'
    )

    addr = f'{temp_dir}/sock'

    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {"pass": "applications/php-path"},
                f'unix:{addr}': {"pass": "applications/php-path"},
            },
            "applications": {
                "php-path": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "root": new_root,
                }
            },
        }
    ), 'configure trailing slash'

    assert client.get(url='/path/')['status'] == 200, 'uri with trailing /'

    resp = client.get(url='/path?q=a')
    assert resp['status'] == 301, 'uri without trailing /'
    assert (
        resp['headers']['Location']
        == f'http://localhost:{port_map.port(8080)}/path/?q=a'
    ), 'Location with query string'

    resp = client.get(
        sock_type='unix',
        addr=addr,
        url='/path',
        headers={'Host': 'foo', 'Connection': 'close'},
    )
    assert resp['status'] == 301, 'uri without trailing /'
    assert (
        resp['headers']['Location'] == 'http://foo/path/'
    ), 'Location with custom Host over UDS'


def test_php_application_forbidden(temp_dir):
    Path(f'{temp_dir}/php-root/path').mkdir(mode=0o000, parents=True)

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/php-path"}},
            "applications": {
                "php-path": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "root": f'{temp_dir}/php-root',
                }
            },
        }
    ), 'forbidden directory'

    assert client.get(url='/path/')['status'] == 403, 'access forbidden'


def test_php_application_extension_check(temp_dir):
    client.load('phpinfo')

    assert client.get(url='/index.wrong')['status'] != 200, 'status'

    new_root = f'{temp_dir}/php'
    Path(new_root).mkdir(parents=True)
    shutil.copy(f'{option.test_dir}/php/phpinfo/index.wrong', new_root)

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/phpinfo"}},
            "applications": {
                "phpinfo": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "root": new_root,
                    "working_directory": new_root,
                }
            },
        }
    ), 'configure new root'

    resp = client.get()
    assert f'{resp["status"]}{resp["body"]}' != '200', 'status new root'


def test_php_application_cwd_root():
    client.load('cwd')
    run_php_application_cwd_root_tests()


def test_php_application_cwd_opcache_disabled():
    client.load('cwd')
    set_opcache('cwd', '0')
    run_php_application_cwd_root_tests()


def test_php_application_cwd_opcache_enabled():
    client.load('cwd')
    set_opcache('cwd', '1')
    run_php_application_cwd_root_tests()


def test_php_application_cwd_script():
    client.load('cwd')
    run_php_application_cwd_script_tests()


def test_php_application_cwd_script_opcache_disabled():
    client.load('cwd')
    set_opcache('cwd', '0')
    run_php_application_cwd_script_tests()


def test_php_application_cwd_script_opcache_enabled():
    client.load('cwd')
    set_opcache('cwd', '1')
    run_php_application_cwd_script_tests()


def test_php_application_path_relative():
    client.load('open')

    assert client.get()['body'] == 'test', 'relative path'

    assert (
        client.get(url='/?chdir=/')['body'] != 'test'
    ), 'relative path w/ chdir'

    assert client.get()['body'] == 'test', 'relative path 2'


def test_php_application_shared_opcache():
    client.load('opcache', limits={'requests': 1})

    r = check_opcache()
    pid = r['headers']['X-Pid']
    assert r['headers']['X-Cached'] == '0', 'not cached'

    r = client.get()

    assert r['headers']['X-Pid'] != pid, 'new instance'
    assert r['headers']['X-Cached'] == '1', 'cached'


def test_php_application_opcache_preload_chdir():
    client.load('opcache')

    check_opcache()

    set_preload('chdir.php')

    assert client.get()['headers']['X-Cached'] == '0', 'not cached'
    assert client.get()['headers']['X-Cached'] == '1', 'cached'


def test_php_application_opcache_preload_ffr():
    client.load('opcache')

    check_opcache()

    set_preload('fastcgi_finish_request.php')

    assert client.get()['headers']['X-Cached'] == '0', 'not cached'
    assert client.get()['headers']['X-Cached'] == '1', 'cached'


def test_php_options_file_cstring_nul():
    # php "options.file" (the php.ini path) is later opened as a
    # NUL-terminated C string; an embedded NUL (survives JSON parsing) or an
    # empty value must be rejected at validation.  "spare": 0 exercises
    # validation without spawning a process.
    def conf_file(value):
        return client.conf(
            {
                "app": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "root": "/app",
                    "options": {"file": value},
                }
            },
            'applications',
        )

    resp = conf_file("/x\0y")
    assert 'null character' in resp.get('detail', ''), 'file nul'

    resp = conf_file("")
    assert 'must not be empty' in resp.get('detail', ''), 'file empty'
    assert 'success' in conf_file("/tmp/php.ini"), 'file valid'


def test_php_application_duplicate_content_length():
    # Two disagreeing Content-Length headers from the application are a
    # response-smuggling primitive: forwarding both lets a downstream proxy or
    # cache that honours the other value desync from the connection.  Neither
    # may reach the client; the body is framed by chunked encoding instead.
    client.load('dup_content_length')

    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert 'Content-Length' not in resp['headers'], 'no Content-Length'
    assert (
        resp['headers']['Transfer-Encoding'] == 'chunked'
    ), 'chunked framing'
    assert resp['body'] == '0123456789', 'body intact'


def test_php_application_comma_content_length():
    # "Content-Length: 10, 200" is the list form of the same disagreement as
    # two separate headers and reaches a downstream parser identically, so it
    # must be rejected identically -- and the response must still be framed.
    client.load('comma_content_length')

    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert 'Content-Length' not in resp['headers'], 'no Content-Length'
    assert (
        resp['headers']['Transfer-Encoding'] == 'chunked'
    ), 'chunked framing'
    assert resp['body'] == '0123456789', 'body intact'


def test_php_application_content_length_not_reinstated():
    # Once a Content-Length has been rejected, a later syntactically valid one
    # must not be taken as the first and used to frame the body.
    client.load('comma_then_valid_content_length')

    resp = client.get()

    assert resp['status'] == 200, 'status'
    assert 'Content-Length' not in resp['headers'], 'no Content-Length'
    assert (
        resp['headers']['Transfer-Encoding'] == 'chunked'
    ), 'chunked framing'
    assert resp['body'] == '0123456789', 'body intact'


def test_php_application_content_type_reset(findall):
    client.load('content_type_reset', processes=1)

    # Request 1: a POST with a form content type, same worker.
    resp1 = client.post(
        headers={
            'Content-Type': 'application/x-www-form-urlencoded',
            'Host': 'localhost',
            'Connection': 'close',
        },
        body='a=1&b=2',
    )
    assert 'post=a,b' in resp1['body']

    # Request 1 may read the body once: that is the form handler this
    # request asked for. A request without the header must not read it at
    # all, because PHP reads the body at request startup when the SAPI
    # content type is set. nxt_php_read_post() records each read, and its
    # record is compiled out without --debug, so only the sanitize (php)
    # leg, which builds --debug and runs this file, fails on the code
    # before the fix. The release legs carry the assertions on $_POST and
    # php://input only.
    debug = bool(findall(r'\[debug\]'))
    reads = len(findall(r'nxt_php_read_post'))

    # Request 2: a POST with NO Content-Type header, same worker.
    resp2 = client.post(
        headers={'Host': 'localhost', 'Connection': 'close'},
        body='c=3&d=4',
    )
    assert '|post=empty' in resp2['body'], 'body must not be parsed as a form'

    if debug:
        reads_after = len(findall(r'nxt_php_read_post'))
        assert reads_after == reads, (
            'a request without a "Content-Type" header read the body: '
            f'{reads} reads before it, {reads_after} after'
        )

    # Request 3: the raw body is still available through php://input when
    # the script asks for it.
    resp3 = client.post(
        url='/?raw',
        headers={'Host': 'localhost', 'Connection': 'close'},
        body='e=5&f=6',
    )
    assert '|post=empty' in resp3['body']
    assert '|raw=e=5&f=6' in resp3['body']


@pytest.mark.parametrize(
    'method,header,status',
    [('get', 'Location: /x', 302), ('head', 'X-Custom: val', 200)],
)
def test_php_application_header_only(
    method, header, status, findall, wait_for_record
):
    client.load('header')

    resp = getattr(client, method)(
        url=f'/?header_only={method}',
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'X-Header': header,
        }
    )
    name, value = header.split(': ', 1)
    assert resp['status'] == status, 'status'
    assert resp['headers'][name] == value, 'response header'
    assert resp['body'] == '', 'body empty'

    # RPC debug records count messages for both the socket and queue paths.
    # The PHP sanitizer CI leg builds with --debug and runs this file.
    if not findall(r'\[debug\]'):
        pytest.skip('response message count needs a --debug build')

    streams = findall(
        rf'\[unit\] #(\d+): {method.upper()} '
        rf'/\?header_only={method} \(0\)$'
    )
    assert len(streams) == 1, f'{method} request stream'
    stream = streams[0]

    last = wait_for_record(
        rf'rpc: stream #{stream} last handler, type (\d+)$'
    )
    assert last is not None, f'{method} response completed'

    # Ignore the request-header acknowledgement: DATA has the same type
    # as the final response message, and must occur exactly once.
    messages = findall(
        rf'rpc: stream #{stream} (?:last )?handler, type {last[1]}$'
    )
    assert len(messages) == 1, f'{method} response messages: {len(messages)}'


def test_php_application_header_name_long(findall, wait_for_record):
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

        assert resp['status'] == 500, f'status {length}'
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
        # PHP sends the headers again at request shutdown.  One line only.
        assert (
            len(findall(rf'\[error\].+name is too long \({length} bytes'))
            == 1
        ), f'one error line {length}'
