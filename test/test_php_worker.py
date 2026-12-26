"""PHP worker mode: one request after another in the same worker script.

The worker script, test/php/worker/index.php, boots once and serves every
request through unit_handle_request().  These tests check that each request
starts from a clean state (superglobals, headers, status, output buffers,
the request body, uploaded files, the session) while the script keeps its
own state, and that the response paths of classic mode (flush(), the
finish functions, large and HEAD responses, keep-alive) work in the loop.
"""

import io
import json
import os
import time

import pytest

from unit.applications.lang.php import ApplicationPHP
from unit.control import Control
from unit.option import option

prerequisites = {'modules': {'php': 'any'}}

client = ApplicationPHP()

WORKER_DIR = 'worker'


def _load(script='index.php', worker=True, **kwargs):
    app = {
        "type": client.get_application_type(),
        "processes": kwargs.pop('processes', {"spare": 0, "max": 1}),
        "root": f'{option.test_dir}/php/{WORKER_DIR}',
        "script": script,
    }

    if worker:
        app["worker"] = True

    for attr in ('environment', 'limits', 'options'):
        if attr in kwargs:
            app[attr] = kwargs.pop(attr)

    assert not kwargs, kwargs

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/worker"}},
            "applications": {"worker": app},
        }
    ), 'load the worker application'


def _json(url='/', **kwargs):
    resp = client.get(url=url, **kwargs)
    assert resp['status'] == 200, resp
    return resp, json.loads(resp['body'])


def _processes():
    status = Control().conf_get('/status')
    return status['applications']['worker']['processes']


def _settled(timeout=5):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if _processes()['starting'] == 0:
            return True
        time.sleep(0.05)
    return False


def _post_json(url='/', **kwargs):
    resp = client.post(url=url, **kwargs)
    assert resp['status'] == 200, resp
    return resp, json.loads(resp['body'])


def _header(resp, name):
    # PHP prints "Content-type"; compare header names without case.
    for key, value in resp['headers'].items():
        if key.lower() == name.lower():
            return value

    return None


def _admin(**ini):
    return {'admin': ini}


def _wait_processes(key, value, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if _processes()[key] == value:
            return True
        time.sleep(0.05)
    return False


def get_flushed(method, url, **kwargs):
    # A copy of the helper of test_php_application.py.  The "flush" action
    # sleeps after flush().  Read for less time than the sleep: what
    # arrives in that time is what flush() sent.  Then read the rest of
    # the response.
    sock = client.http(method, url=url, no_recv=True, **kwargs)

    early = client.recvall(sock, read_timeout=0.5).decode()
    rest = client.recvall(sock).decode()
    sock.close()

    resp = client._resp_to_dict(early + rest)

    if resp['headers'].get('Transfer-Encoding') == 'chunked':
        resp['body'] = client._parse_chunked_body(resp['body']).decode()

    return early, resp


def test_php_worker_request_cycle():
    _load()

    resp1, data1 = _json('/?a=1')
    resp2, data2 = _json('/?b=2')

    assert data1['pid'] == data2['pid'], 'one process'
    assert data1['count'] == 1, 'first request'
    assert data2['count'] == 2, 'the script state stays'
    assert data1['get'] == {'a': '1'}, 'first query'
    assert data2['get'] == {'b': '2'}, 'second query'
    assert data2['server']['REQUEST_URI'] == '/?b=2', 'REQUEST_URI'
    assert resp1['headers']['X-Count'] == '1', 'first X-Count'
    assert resp2['headers']['X-Count'] == '2', 'second X-Count'

    boot = data2['boot']

    assert boot['is_worker'] is True, 'unit_is_worker() at boot'
    assert boot['script_filename'].endswith(
        '/php/worker/index.php'
    ), 'SCRIPT_FILENAME at boot'
    assert boot['request_headers'] == [], 'no request at boot'
    assert boot['response_headers'] == [], 'no response at boot'
    assert boot['finish'] is False, 'nothing to finish at boot'


def test_php_worker_superglobals_do_not_leak():
    _load()

    resp = client.post(
        url='/?do=leak&g=1',
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Content-Type': 'application/x-www-form-urlencoded',
            'Cookie': 'c=1',
            'X-Custom': 'v',
        },
        body='p=1',
    )
    assert resp['status'] == 404, 'the leak request'

    _, data = _json('/')

    assert data['get'] == [], '$_GET'
    assert data['post'] == [], '$_POST'
    assert data['cookie'] == [], '$_COOKIE'
    assert data['request'] == [], '$_REQUEST'
    assert data['files'] == [], '$_FILES'
    assert data['server']['LEAK'] is None, '$_SERVER write'
    assert data['server']['HTTP_X_CUSTOM'] is None, '$_SERVER header'
    assert data['server']['HTTP_COOKIE'] is None, '$_SERVER cookie'
    assert data['server']['REQUEST_METHOD'] == 'GET', 'REQUEST_METHOD'
    assert data['env_boot'] == 'boot', '$_ENV stays'
    assert data['session_set'] is False, '$_SESSION'


def test_php_worker_superglobals_jit_off():
    _load(options=_admin(auto_globals_jit='0', variables_order='EGPCS'))

    _, data1 = _json('/?a=1')
    _, data2 = _json('/?b=1')

    assert data2['get'] == {'b': '1'}, '$_GET'
    assert data2['request'] == {'b': '1'}, '$_REQUEST'
    assert data1['env_boot'] == 'boot', 'first $_ENV'
    assert data2['env_boot'] == 'boot', 'second $_ENV'


def test_php_worker_header_reset():
    _load(options=_admin(expose_php='0'))

    resp = client.get(url='/?do=leak')

    assert resp['status'] == 404, 'leak status'
    assert _header(resp, 'X-Leak') == '1', 'leak header'
    assert _header(resp, 'Content-Type').startswith(
        'text/plain'
    ), 'leak Content-Type'

    resp, data = _json('/')

    assert _header(resp, 'X-Leak') is None, 'header reset'
    assert _header(resp, 'Content-Type').startswith(
        'text/html'
    ), 'Content-Type reset'
    assert data['start']['headers_list'] == [], 'header list'
    assert data['start']['code'] == 200, 'status'
    assert data['start']['headers_sent'] is False, 'headers_sent()'


def test_php_worker_output_buffering_on():
    _load(options=_admin(output_buffering='4096'))

    for _ in range(2):
        _, data = _json('/')
        assert data['start']['ob_level'] == 1, 'one output buffer'

    resp = client.get(url='/?do=obstart')
    assert resp['body'] == 'buffered', 'an open buffer is flushed'

    _, data = _json('/')
    assert data['start']['ob_level'] == 1, 'the open buffer is gone'


def test_php_worker_output_buffering_off():
    _load(options=_admin(output_buffering='0'))

    _, data = _json('/')
    assert data['start']['ob_level'] == 0, 'no output buffer'

    resp = client.get(url='/?do=obstart')
    assert resp['body'] == 'buffered', 'an open buffer is flushed'

    _, data = _json('/')
    assert data['start']['ob_level'] == 0, 'the open buffer is gone'


def test_php_worker_flush_headers():
    _load(options=_admin(output_buffering='0'))

    early, resp = get_flushed('GET', '/?do=flush&sleep=2')

    assert resp['status'] == 200
    assert resp['body'] == 'part2;headers_sent=true;part3;', 'headers_sent()'
    assert early.startswith('HTTP/1.1 200 OK\r\n'), 'status line before sleep'
    assert 'X-Flush: 1\r\n' in early, 'headers before sleep'
    assert 'Transfer-Encoding: chunked\r\n' in early, 'chunked'
    assert early.endswith('\r\n\r\n'), 'header end before sleep'
    assert 'part2' not in early, 'no body before sleep'

    early, resp = get_flushed('HEAD', '/?do=flush&sleep=2')

    assert resp['status'] == 200, 'HEAD status'
    assert resp['headers']['X-Flush'] == '1', 'HEAD header'
    assert resp['body'] == '', 'HEAD body'

    assert client.get()['status'] == 200, 'the worker survived'


def test_php_worker_flush_output_buffering():
    _load(options=_admin(output_buffering='4096'))

    early, resp = get_flushed('GET', '/?do=flush&sleep=2&part1')

    assert resp['status'] == 200
    assert (
        resp['body'] == 'part1;part2;headers_sent=true;part3;'
    ), 'headers_sent()'
    assert early.endswith('\r\n\r\n'), 'header end before sleep'
    assert 'part1' not in early, 'part1 stays in the output buffer'


def test_php_worker_finish_request(findall, wait_for_record):
    _load()

    resp = client.get(url='/?do=finish')
    assert resp['status'] == 200, 'unit_finish_request() status'
    assert resp['body'] == 'first;', 'unit_finish_request() body'
    assert wait_for_record(r'worker: finish true false GET') is not None

    pid = int(resp['headers']['X-Pid'])

    _, data = _json('/')
    assert data['count'] == 2, 'unit_finish_request() next request'
    assert data['pid'] == pid, 'same process'

    resp = client.get(url='/?do=fcgi')
    assert resp['status'] == 200, 'fastcgi_finish_request() status'
    assert resp['body'] == 'first;', 'fastcgi_finish_request() body'
    assert wait_for_record(r'worker: fcgi true false GET') is not None

    _, data = _json('/')
    assert data['count'] == 4, 'fastcgi_finish_request() next request'
    assert data['pid'] == pid, 'same process'

    assert findall(r'\[alert\]') == [], 'no alert'


def test_php_worker_finish_request_detached():
    _load(processes={'max': 1, 'spare': 0})

    _, data = _json('/')
    pid = data['pid']

    start = time.time()
    resp = client.get(url='/?do=finish&sleep=3')
    elapsed = time.time() - start

    assert resp['body'] == 'first;', 'finish body'
    assert elapsed < 1.5, 'the response does not wait for the handler'

    assert _wait_processes('detached', 1, 2), 'detached during the work'
    assert _wait_processes('detached', 0, 10), 'not detached after the work'

    _, data = _json('/')
    assert data['pid'] == pid, 'same process'


def test_php_worker_finish_request_forgets_request(wait_for_record):
    _load()

    resp = client.post(
        url='/?do=finparse',
        headers={
            'Host': 'localhost',
            'Content-Type': 'application/x-www-form-urlencoded',
            'Connection': 'close',
        },
        body='a=1',
    )
    assert resp['status'] == 200, 'status'
    assert resp['body'] == 'first;', 'body'
    pid = _header(resp, 'X-Pid')

    record = wait_for_record(r'worker: finparse .*')
    assert record is not None, 'the handler ran to its end'

    _, info = _json()
    assert info['pid'] == int(pid), 'the worker keeps running'

    if 'finparse none;' in record.group(0):
        pytest.skip('this PHP has no request_parse_body()')

    # A debug build fills the released request with 0xA5, and PHP read
    # 'Content-Type "" is not supported' from it.
    assert record.group(0) == (
        'worker: finparse RequestParseBodyException: '
        'Request does not provide a content type; 200'
    ), 'no request data after the finish'


def test_php_worker_post_body():
    _load()

    streams = []

    for i in range(5):
        _, data = _post_json(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Content-Type': 'application/x-www-form-urlencoded',
            },
            body=f'x={i}',
        )

        assert data['post'] == {'x': str(i)}, '$_POST'
        assert data['input'] == f'x={i}', 'php://input'

        streams.append(data['streams'])

    assert streams[1] == streams[4], 'no stream left behind'


def test_php_worker_large_body_no_fd_leak():
    if not os.path.isdir('/proc/self/fd'):
        pytest.skip('no /proc/self/fd')

    _load(options=_admin(post_max_size='16M', memory_limit='128M'))

    body = 'x' * 3145728
    seen = []

    for _ in range(4):
        _, data = _post_json(
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Content-Type': 'text/plain',
            },
            body=body,
        )

        assert data['input_len'] == 3145728, 'php://input length'
        assert data['tmp_fds'] == 1, 'the temporary file of this body'

        seen.append(data)

    _, data = _json('/')
    assert data['tmp_fds'] == 0, 'no temporary file left behind'
    assert seen[3]['mem'] - seen[1]['mem'] < 65536, 'no memory left behind'


def test_php_worker_held_input_released():
    if not os.path.isdir('/proc/self/fd'):
        pytest.skip('no /proc/self/fd')

    _load()

    _json('/')
    _, base = _json('/')

    # A body over 16 KiB is kept in a temporary file, so each body that
    # stays has a descriptor of a temporary file.
    body = 'x' * 102400
    seen = []

    for _ in range(5):
        resp = client.post(
            url='/?do=hold',
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Content-Type': 'text/plain',
            },
            body=body,
        )
        assert resp['body'] == '102400', 'php://input length'

        _, data = _json('/')
        seen.append((data['tmp_fds'], data['streams']))

    assert base['tmp_fds'] == 0, 'no temporary file before'
    assert seen == [
        (1, base['streams'] + 3)
    ] * 5, 'only the body of the open handle stays'

    assert client.get(url='/?do=drop')['body'] == 'dropped', 'drop'

    _, data = _json('/')

    assert data['tmp_fds'] == 0, 'the body is freed with its handle'
    assert data['streams'] == base['streams'], 'no stream left behind'


def test_php_worker_url_rewriter_reset():
    _load(options={'user': {'url_rewriter.tags': 'form='}})

    resp = client.get(url='/?do=rewrite&name=t&value=secret')
    assert resp['body'] == (
        '<form action="/f"><input type="hidden" name="t" value="secret" />'
        '</form>'
    ), 'output_add_rewrite_var()'

    resp = client.get(url='/?do=form')
    assert resp['body'] == '<form action="/f"></form>', 'the value is reset'

    resp = client.get(url='/?do=rewrite&name=a&value=b')
    assert resp['body'] == (
        '<form action="/f"><input type="hidden" name="a" value="b" />'
        '</form>'
    ), 'output_add_rewrite_var() in a later request'


def test_php_worker_ini_and_env_persist():
    _load(options={'user': {'precision': '14'}})

    _, data = _json('/')
    assert data['precision'] == '14', 'precision before'
    assert data['put'] is False, 'no WORKER_PUT before'

    assert client.get(url='/?do=iniset')['body'] == 'set', 'iniset'

    _, data = _json('/')
    assert data['precision'] == '5', 'ini_set() stays'
    assert data['put'] == 'put', 'putenv() stays'


def test_php_worker_upload(temp_dir):
    _load(options=_admin(upload_tmp_dir=temp_dir))

    resp = client.post(
        url='/?do=upload',
        body={
            'f': {
                'filename': 'a.txt',
                'type': 'text/plain',
                'data': io.StringIO('DATA'),
            }
        },
    )
    assert resp['status'] == 200, 'upload'

    data = json.loads(resp['body'])

    assert data['name'] == 'a.txt', 'file name'
    assert data['size'] == 4, 'file size'
    assert data['uploaded'] is True, 'is_uploaded_file()'

    _, data = _json('/')

    assert data['files'] == [], '$_FILES reset'
    assert data['prev_tmp_exists'] is False, 'temp file removed'

    left = [name for name in os.listdir(temp_dir) if name.startswith('php')]
    assert left == [], 'no temp file left'


def test_php_worker_cookies_and_auth():
    _load()

    _, data = _post_json(
        url='/?a=1',
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Content-Type': 'application/x-www-form-urlencoded',
            'Authorization': 'Basic dXNlcjpwYXNz',
            'Cookie': 'k=v',
        },
        body='x=1',
    )

    assert data['server']['PHP_AUTH_USER'] == 'user', 'auth user'
    assert data['server']['PHP_AUTH_PW'] == 'pass', 'auth password'
    assert data['cookie'] == {'k': 'v'}, 'cookie'
    assert data['filter_get'] in ('1', 'nofilter'), 'filter_input()'

    for _ in range(3):
        _, data = _post_json(
            url='/?b=1',
            headers={
                'Host': 'localhost',
                'Connection': 'close',
                'Content-Type': 'application/x-www-form-urlencoded',
            },
            body='y=1',
        )

    assert data['server']['PHP_AUTH_USER'] is None, 'auth user reset'
    assert data['server']['PHP_AUTH_PW'] is None, 'auth password reset'
    assert data['cookie'] == [], 'cookie reset'
    assert data['filter_get'] in (None, 'nofilter'), 'filter reset'
    assert data['post'] == {'y': '1'}, '$_POST'


def test_php_worker_session_isolation(temp_dir):
    _load(options=_admin(**{'session.save_path': temp_dir}))

    resp1 = client.get(url='/?do=session')
    assert resp1['status'] == 200, 'first session'

    if resp1['body'] == 'no session':
        pytest.skip('session extension is not loaded')

    resp2 = client.get(url='/?do=session')
    assert resp2['status'] == 200, 'second session'

    id1, n1 = resp1['body'].split()
    id2, n2 = resp2['body'].split()

    assert id1 != id2, 'a new client gets a new session'
    assert n1 == '1', 'first counter'
    assert n2 == '1', 'second counter'

    resp = client.get(
        url='/?do=session',
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'Cookie': f'PHPSESSID={id1}',
        },
    )
    assert resp['body'] == f'{id1} 2', 'the first client resumes its session'

    _, data = _json('/')
    assert data['session_set'] is False, '$_SESSION reset'


def test_php_worker_session_handler_dropped(temp_dir):
    """A save handler of one request does not break the next one.

    session_set_save_handler() sets "session.save_handler" to "user" and the
    handler ends with its request.  A request without a handler of its own
    must get the configured one again, as in classic mode.
    """

    _load(options=_admin(**{'session.save_path': temp_dir}))

    if client.get(url='/?do=session')['body'] == 'no session':
        pytest.skip('session extension is not loaded')

    for _ in range(2):
        resp = client.get(url='/?do=savehandler&set=1')
        assert resp['body'] == 'user 1', 'a handler of the script'

        resp = client.get(url='/?do=savehandler')
        assert resp['status'] == 200, 'no handler'
        assert resp['body'] == 'files 1', 'the configured handler'


@pytest.mark.parametrize('kind', ['object', 'functions'])
def test_php_worker_session_handler_boot(temp_dir, kind):
    """A save handler that the script sets before the loop serves each request.

    The one that a request sets ends with that request, and the first one is
    back in the next.
    """

    _load(
        script='savehandler.php',
        environment={'HANDLER': kind},
        options=_admin(**{'session.save_path': temp_dir}),
    )

    _, first = _json()
    if first == 'no session':
        pytest.skip('session extension is not loaded')

    assert first == ['user', 'boot', 1], 'first request'

    _, body = _json()
    assert body == ['user', 'boot', 2], 'second request'

    _, body = _json(url='/?set=1')
    assert body == ['user', 'request', 1], 'a handler of the request'

    _, body = _json()
    assert body == ['user', 'boot', 3], 'the first handler is back'

    _, body = _json(url='/?files=1')
    assert body[0] == 'files', 'session.save_handler of the request'

    _, body = _json()
    assert body == ['user', 'boot', 4], 'and back after it'

    assert client.get(url='/?exit=1')['body'] == 'exit'

    _, body = _json()
    assert body == ['user', 'boot', 1], 'the handler of a new process'


def test_php_worker_time_limit_reset():
    _load()

    limit = client.get(url='/?do=limit')['body']
    assert limit != '77'

    for _ in range(2):
        assert client.get(url='/?do=limit&n=77')['body'] == '77'

        resp = client.get(url='/?do=limit')
        assert resp['body'] == limit, 'the limit of the next request'


def test_php_worker_stat_cache_reset(temp_dir):
    """PHP keeps the result of the last stat(); it ends with its request."""

    _load()

    path = f'{temp_dir}/stat'
    url = f'/?do=stat&file={path}'

    with open(path, 'w', encoding='utf-8') as f:
        f.write('1234')

    assert client.get(url=url)['body'] == '[true,4]'

    with open(path, 'a', encoding='utf-8') as f:
        f.write('56')

    assert client.get(url=url)['body'] == '[true,6]', 'the size changed'

    os.remove(path)

    assert client.get(url=url)['body'] == '[false,false]', 'no file'


def test_php_worker_session_sid(temp_dir):
    # session.use_only_cookies=0 defines SID with the session id.  PHP 8.4
    # and later deprecate both.
    _load(
        options=_admin(
            **{
                'session.save_path': temp_dir,
                'session.use_only_cookies': '0',
                'display_errors': '0',
                'error_reporting': str(32767 & ~8192),
            }
        )
    )

    resp = client.get(url='/?do=session')
    if resp['body'] == 'no session':
        pytest.skip('session extension is not loaded')

    resp = client.get(url='/?do=sid&start=1')
    assert resp['status'] == 200, 'first client'
    assert resp['body'].startswith('SID=PHPSESSID='), 'SID of a session'
    id1 = resp['body'][len('SID=PHPSESSID='):]
    assert id1 != '', 'the first session id'

    # Another client, which starts no session.
    resp = client.get(url='/?do=sid')
    assert resp['status'] == 200, 'second client'
    assert id1 not in resp['body'], 'SID of the first client does not leak'
    assert resp['body'] in ('SID=', 'undefined'), 'SID is empty'

    resp = client.get(url='/?do=sid&start=1')
    assert resp['body'].startswith('SID=PHPSESSID='), 'SID of a new session'
    id3 = resp['body'][len('SID=PHPSESSID='):]
    assert id3 not in ('', id1), 'a new session id'


def test_php_worker_request_headers():
    _load()

    resp = client.get(
        url='/?do=headers',
        headers={
            'Host': 'localhost',
            'Connection': 'close',
            'X-Custom-Header': 'v',
        },
    )
    assert resp['status'] == 200

    data = json.loads(resp['body'])
    request = data['request_headers']
    response = data['response_headers']

    assert request['Host'] == 'localhost', 'Host'
    assert request['X-Custom-Header'] == 'v', 'X-Custom-Header'
    assert request['Connection'] == 'close', 'Connection'
    assert response['X-A'] == '1', 'X-A'
    assert response['X-Pid'] == resp['headers']['X-Pid'], 'X-Pid'


def test_php_worker_api_in_classic_mode(wait_for_record):
    _load(
        script='classic.php',
        worker=False,
        options=_admin(expose_php='0'),
    )

    resp = client.get()

    assert resp['status'] == 200
    assert 'after finish' not in resp['body'], 'the response ended'

    data = json.loads(resp['body'])

    assert data['exists'] == [True] * 5, 'the functions exist'
    assert data['is_worker'] is False, 'unit_is_worker()'
    assert data['request_headers']['Host'] == 'localhost', 'request headers'
    assert data['response_headers'] == {'X-Classic': '1'}, 'response headers'
    assert data['handle'] == (
        'RuntimeException: unit_handle_request() called while not in '
        'worker mode'
    ), 'unit_handle_request()'
    assert wait_for_record(r'classic: finish true') is not None


def test_php_worker_reset_statics():
    _load()

    def statics(reset=''):
        resp = client.get(url=f'/?do=statics{reset}')
        assert resp['status'] == 200, resp
        return json.loads(resp['body'])

    first = statics()
    names = ('function', 'kept', 'method', 'other')
    assert [first[n] for n in names] == [1, 1, 1, 1], 'first'
    assert first['object'] is False, 'first object'

    second = statics()
    assert [second[n] for n in names] == [2, 2, second['method'], 2], 'stay'
    assert second['method'] > 1, 'method stays'
    assert second['object'] is True, 'object stays'

    third = statics('&reset=1')
    assert third['reset'] >= 3, 'number of functions'
    assert third['function'] == 1, 'function reset'
    assert third['method'] == 1, 'method reset'
    assert third['child'] == first['child'], 'inherited method reset'
    assert third['kept'] == 3, 'function in the keep list'
    assert third['other'] == 3, 'class without the prefix'
    assert third['object'] is False, 'object reset'

    assert statics()['function'] == 2, 'counts again'


def test_php_worker_nested_call():
    _load()

    resp = client.get(url='/?do=nested')
    assert resp['status'] == 200
    assert resp['body'] == (
        'RuntimeException: unit_handle_request() called from a request '
        'handler'
    ), 'nested call'

    _, data = _json('/')
    assert data['count'] == 2, 'the loop goes on'


def test_php_worker_big_response():
    _load()

    resp = client.get(url='/?do=big&n=5000000')
    assert resp['status'] == 200, 'big status'
    assert len(resp['body']) == 5000000, 'big body'

    resp = client.head(url='/?do=big&n=1000')
    assert resp['status'] == 200, 'HEAD status'
    assert resp['body'] == '', 'HEAD body'


def test_php_worker_keepalive():
    _load()

    keepalive = {'Host': 'localhost', 'Connection': 'keep-alive'}

    resp, sock = client.get(
        headers=keepalive, start=True, framed=True, read_timeout=1
    )
    assert json.loads(resp['body'])['count'] == 1, 'keep-alive 1'

    resp, sock = client.get(
        sock=sock, headers=keepalive, start=True, framed=True, read_timeout=1
    )
    assert json.loads(resp['body'])['count'] == 2, 'keep-alive 2'

    resp = client.get(sock=sock)
    assert json.loads(resp['body'])['count'] == 3, 'keep-alive 3'
