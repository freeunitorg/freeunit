import json
import re
import time

import pytest

from unit.applications.lang.python import ApplicationPython
from unit.option import option

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()


def load(script):
    client.load(script)

    assert 'success' in client.conf(
        f'"{option.temp_dir}/access.log"', 'access_log'
    ), 'access_log configure'


def set_format(log_format):
    assert 'success' in client.conf(
        {
            'path': f'{option.temp_dir}/access.log',
            'format': log_format,
        },
        'access_log',
    ), 'access_log format'


def set_if(condition):
    assert 'success' in client.conf(json.dumps(condition), 'access_log/if')


def test_access_log_keepalive(wait_for_record):
    load('mirror')

    assert client.get()['status'] == 200, 'init'

    (_, sock) = client.post(
        headers={
            'Host': 'localhost',
            'Connection': 'keep-alive',
        },
        start=True,
        body='01234',
        read_timeout=1,
    )

    assert (
        wait_for_record(r'"POST / HTTP/1.1" 200 5', 'access.log') is not None
    ), 'keepalive 1'

    _ = client.post(sock=sock, body='0123456789')

    assert (
        wait_for_record(r'"POST / HTTP/1.1" 200 10', 'access.log') is not None
    ), 'keepalive 2'

    sock.close()


def test_access_log_pipeline(wait_for_record):
    load('empty')

    client.http(
        b"""GET / HTTP/1.1
Host: localhost
Referer: Referer-1

GET / HTTP/1.1
Host: localhost
Referer: Referer-2

GET / HTTP/1.1
Host: localhost
Referer: Referer-3
Connection: close

""",
        raw_resp=True,
        raw=True,
    )

    assert (
        wait_for_record(r'"GET / HTTP/1.1" 200 0 "Referer-1" "-"', 'access.log')
        is not None
    ), 'pipeline 1'
    assert (
        wait_for_record(r'"GET / HTTP/1.1" 200 0 "Referer-2" "-"', 'access.log')
        is not None
    ), 'pipeline 2'
    assert (
        wait_for_record(r'"GET / HTTP/1.1" 200 0 "Referer-3" "-"', 'access.log')
        is not None
    ), 'pipeline 3'


def test_access_log_ipv6(wait_for_record):
    load('empty')

    assert 'success' in client.conf(
        {"[::1]:8080": {"pass": "applications/empty"}}, 'listeners'
    )

    client.get(sock_type='ipv6')

    assert (
        wait_for_record(
            r'::1 - - \[.+\] "GET / HTTP/1.1" 200 0 "-" "-"', 'access.log'
        )
        is not None
    ), 'ipv6'


def test_access_log_unix(temp_dir, wait_for_record):
    load('empty')

    addr = f'{temp_dir}/sock'

    assert 'success' in client.conf(
        {f'unix:{addr}': {"pass": "applications/empty"}}, 'listeners'
    )

    client.get(sock_type='unix', addr=addr)

    assert (
        wait_for_record(
            r'unix: - - \[.+\] "GET / HTTP/1.1" 200 0 "-" "-"', 'access.log'
        )
        is not None
    ), 'unix'


def test_access_log_referer(wait_for_record):
    load('empty')

    client.get(
        headers={
            'Host': 'localhost',
            'Referer': 'referer-value',
            'Connection': 'close',
        }
    )

    assert (
        wait_for_record(
            r'"GET / HTTP/1.1" 200 0 "referer-value" "-"', 'access.log'
        )
        is not None
    ), 'referer'


def test_access_log_user_agent(wait_for_record):
    load('empty')

    client.get(
        headers={
            'Host': 'localhost',
            'User-Agent': 'user-agent-value',
            'Connection': 'close',
        }
    )

    assert (
        wait_for_record(
            r'"GET / HTTP/1.1" 200 0 "-" "user-agent-value"', 'access.log'
        )
        is not None
    ), 'user agent'


def test_access_log_http10(wait_for_record):
    load('empty')

    client.get(http_10=True)

    assert (
        wait_for_record(r'"GET / HTTP/1.0" 200 0 "-" "-"', 'access.log')
        is not None
    ), 'http 1.0'


def test_access_log_partial(wait_for_record):
    load('empty')

    assert client.post()['status'] == 200, 'init'

    _ = client.http(b"""GE""", raw=True, read_timeout=1)

    time.sleep(1)

    assert (
        wait_for_record(r'"-" 400 0 "-" "-"', 'access.log') is not None
    ), 'partial'


def test_access_log_partial_2(wait_for_record):
    load('empty')

    assert client.post()['status'] == 200, 'init'

    client.http(b"""GET /\n""", raw=True)

    assert (
        wait_for_record(r'"-" 400 \d+ "-" "-"', 'access.log') is not None
    ), 'partial 2'


def test_access_log_partial_3(wait_for_record):
    load('empty')

    assert client.post()['status'] == 200, 'init'

    _ = client.http(b"""GET / HTTP/1.1""", raw=True, read_timeout=1)

    time.sleep(1)

    assert (
        wait_for_record(r'"-" 400 0 "-" "-"', 'access.log') is not None
    ), 'partial 3'


def test_access_log_partial_4(wait_for_record):
    load('empty')

    assert client.post()['status'] == 200, 'init'

    _ = client.http(b"""GET / HTTP/1.1\n""", raw=True, read_timeout=1)

    time.sleep(1)

    assert (
        wait_for_record(r'"-" 400 0 "-" "-"', 'access.log') is not None
    ), 'partial 4'


@pytest.mark.skip('not yet')
def test_access_log_partial_5(wait_for_record):
    load('empty')

    assert client.post()['status'] == 200, 'init'

    client.get(headers={'Connection': 'close'})

    assert (
        wait_for_record(r'"GET / HTTP/1.1" 400 \d+ "-" "-"', 'access.log')
        is not None
    ), 'partial 5'


def test_access_log_get_parameters(wait_for_record):
    load('empty')

    client.get(url='/?blah&var=val')

    assert (
        wait_for_record(
            r'"GET /\?blah&var=val HTTP/1.1" 200 0 "-" "-"', 'access.log'
        )
        is not None
    ), 'get parameters'


def test_access_log_delete(search_in_file):
    load('empty')

    assert 'success' in client.conf_delete('access_log')

    client.get(url='/delete')

    assert search_in_file(r'/delete', 'access.log') is None, 'delete'


def test_access_log_change(temp_dir, wait_for_record):
    load('empty')

    client.get()

    assert 'success' in client.conf(f'"{temp_dir}/new.log"', 'access_log')

    client.get()

    assert (
        wait_for_record(r'"GET / HTTP/1.1" 200 0 "-" "-"', 'new.log')
        is not None
    ), 'change'


def test_access_log_long_path(skip_alert, temp_dir, wait_for_record):
    skip_alert(r'File name too long', r'failed to apply new conf')

    load('empty')

    # Main gets such a path in several buffers.
    assert 'error' in client.conf(
        f'"{temp_dir}/{"a" * 20000}"', 'access_log'
    )

    # The next change is applied.
    assert 'success' in client.conf(f'"{temp_dir}/new.log"', 'access_log')

    client.get()

    assert wait_for_record(r'"GET / HTTP/1.1" 200', 'new.log')


def test_access_log_format(wait_for_record):
    load('empty')

    def check_format(log_format, expect, url='/'):
        set_format(log_format)

        assert client.get(url=url)['status'] == 200
        assert wait_for_record(expect, 'access.log') is not None, 'found'

    log_format = 'BLAH\t0123456789'
    check_format(log_format, log_format)
    check_format('$uri $status $uri $status', '/ 200 / 200')

    log_format = {
        'status': '$status',
        'uri': '$uri'
    }
    check_format(log_format, '{"status":"200","uri":"/"}')


def _read_log_lines():
    with open(
        f'{option.temp_dir}/access.log', 'r', encoding='utf-8', errors='strict'
    ) as f:
        return [ln for ln in f.read().splitlines() if ln]


def test_access_log_text_escape(wait_for_record):
    load('empty')

    # A percent-encoded CRLF in the target reaches "$uri" decoded, so without
    # escaping these bytes end the record and start one the client wrote.
    set_format('$remote_addr "$uri" $status')

    assert (
        client.get(url='/%0d%0a1.2.3.4%20"GET%20/forged"%20200')['status']
        == 200
    )
    assert wait_for_record(r'\\x0D\\x0A', 'access.log') is not None

    lines = _read_log_lines()

    assert len(lines) == 1, 'one request, one record'
    assert '\\x0D\\x0A' in lines[0], 'the CRLF is escaped, not written'
    assert '\\x22GET /forged\\x22 200' in lines[0], 'the quotes are escaped too'


def test_access_log_text_escape_leaves_the_format_alone(wait_for_record):
    load('empty')

    # The operator's own format text is not a value and is written as it is;
    # only what a variable expands to is escaped.
    set_format('start\t"$uri"\tend')

    assert client.get(url='/ok')['status'] == 200
    assert wait_for_record(r'start', 'access.log') is not None

    line = _read_log_lines()[-1]

    assert line == 'start\t"/ok"\tend', 'tabs in the format survive'


def test_access_log_text_escape_njs(require, wait_for_record):
    require({'modules': {'njs': 'any'}})

    load('empty')

    # An njs format produces the whole record, so all of it is escaped --
    # the quotes written here included.  The client's CRLF must not reach the
    # file, and the record must be exactly as long as it claims: the newline
    # it ends with is appended inside the generated function, so a length that
    # counted the flag bit instead of a 0/1 would report pool memory past the
    # end of the record.
    set_format('`${vars.remote_addr} "${vars.uri}"`')

    assert client.get(url='/%0d%0aFORGED')['status'] == 200
    assert wait_for_record(r'FORGED', 'access.log') is not None

    # On the raw bytes, not on split lines: three stray bytes that happened to
    # be newlines would vanish into a line split and the record would still
    # look right.
    with open(f'{option.temp_dir}/access.log', 'rb') as f:
        raw = f.read()

    assert (
        raw == b'127.0.0.1 \\x22/\\x0D\\x0AFORGED\\x22\n'
    ), 'one record, one newline, nothing after'


def test_access_log_object_escape(wait_for_record):
    load('empty')

    # Every character below is significant inside a JSON string: the first
    # chunk closes the "ua" member and opens a forged one, then come a bare
    # quote, a backslash, a control character (HTAB is legal in a field
    # value) and a multi-byte UTF-8 sequence.
    evil = '", "injected": "1 " \\ \t \u00e9'

    set_format({'status': '$status', 'ua': '$header_user_agent'})

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'User-Agent': evil,
                'Connection': 'close',
            }
        )['status']
        == 200
    )
    assert wait_for_record(r'"status":"200"', 'access.log') is not None

    line = _read_log_lines()[-1]

    record = json.loads(line)

    assert list(record.keys()) == ['status', 'ua'], 'no injected members'
    assert record['status'] == '200'
    assert record['ua'] == evil, 'value round-trips'


def test_access_log_object_escape_is_not_the_text_escape(wait_for_record):
    load('empty')

    # The other half of the split: the object format escapes as JSON and must
    # not also take the text format's escaping, or a reader would get "\x0D"
    # where JSON says "\r" and the member would no longer round-trip.
    set_format({'uri': '$uri', 'status': '$status'})

    assert client.get(url='/%0d%0aFORGED')['status'] == 200
    assert wait_for_record(r'FORGED', 'access.log') is not None

    record = json.loads(_read_log_lines()[-1])

    assert record['uri'] == '/\r\nFORGED', 'the bytes round-trip through JSON'
    assert '\\x0D' not in record['uri'], 'not escaped twice'


def test_access_log_object_escape_njs(require, wait_for_record):
    require({'modules': {'njs': 'any'}})

    load('empty')

    evil = '", "injected": "1 " \\ \t \u00e9'

    set_format({'uri': '`${vars.uri}`', 'ua': '$header_user_agent'})

    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'User-Agent': evil,
                'Connection': 'close',
            }
        )['status']
        == 200
    )
    assert wait_for_record(r'"uri":"/"', 'access.log') is not None

    record = json.loads(_read_log_lines()[-1])

    assert list(record.keys()) == ['uri', 'ua'], 'no injected members'
    assert record['uri'] == '/'
    assert record['ua'] == evil, 'value round-trips'


def test_access_log_variables(wait_for_record):
    load('mirror')

    # $body_bytes_sent

    set_format('$uri $body_bytes_sent')
    body = '0123456789' * 50
    client.post(url='/bbs', body=body, read_timeout=1)
    assert (
        wait_for_record(fr'^\/bbs {len(body)}$', 'access.log') is not None
    ), '$body_bytes_sent'


def test_access_log_body_bytes_sent_chunked(wait_for_record):
    # The application sets no Content-Length, so the response is chunked.
    # $body_bytes_sent counts the chunk framing.  It does not count the
    # empty line that ends the header.
    load('chunked')
    set_format('$uri $body_bytes_sent')

    body = '0123456789'

    resp = client.post(url='/data', body=body)
    assert resp['status'] == 200
    assert resp['headers']['Transfer-Encoding'] == 'chunked'
    assert resp['body'] == body

    # "a\r\n0123456789\r\n0\r\n\r\n" is 20 bytes.
    record = wait_for_record(r'^/data \d+$', 'access.log')
    assert record is not None, 'data record'
    assert record.group(0) == '/data 20', 'chunked body'

    # An empty body has only the last chunk: "0\r\n\r\n" is 5 bytes.
    resp = client.get(url='/empty')
    assert resp['status'] == 200
    assert resp['headers']['Transfer-Encoding'] == 'chunked'
    assert resp['body'] == ''

    record = wait_for_record(r'^/empty \d+$', 'access.log')
    assert record is not None, 'empty record'
    assert record.group(0) == '/empty 5', 'empty chunked body'


def test_access_log_if(search_in_file, wait_for_record):
    load('empty')
    set_format('$uri')

    def try_if(condition):
        set_if(condition)
        assert client.get(url=f'/{condition}')['status'] == 200

    # const

    try_if('')
    try_if('0')
    try_if('false')
    try_if('undefined')
    try_if('!')
    try_if('!null')
    try_if('1')

    # variable

    set_if('$arg_foo')
    assert client.get(url='/bar?bar')['status'] == 200
    assert client.get(url='/foo_empty?foo')['status'] == 200
    assert client.get(url='/foo?foo=1')['status'] == 200

    # check results

    assert wait_for_record(r'^/foo$', 'access.log') is not None

    assert search_in_file(r'^/$', 'access.log') is None
    assert search_in_file(r'^/0$', 'access.log') is None
    assert search_in_file(r'^/false$', 'access.log') is None
    assert search_in_file(r'^/undefined$', 'access.log') is None
    assert search_in_file(r'^/!$', 'access.log') is not None
    assert search_in_file(r'^/!null$', 'access.log') is not None
    assert search_in_file(r'^/1$', 'access.log') is not None

    assert search_in_file(r'^/bar$', 'access.log') is None
    assert search_in_file(r'^/foo_empty$', 'access.log') is None


def set_routes(routes):
    assert 'success' in client.conf(routes, 'routes'), 'routes'
    assert 'success' in client.conf(
        {"*:8080": {"pass": "routes/main"}}, 'listeners'
    ), 'listeners'


def check_logged(expected, search_in_file, wait_for_record):
    """The keys are targets in the order of the requests.

    The log is written in the order of the requests, so with the record of
    the last request in the file, a missing record will not come any more.
    """

    for target in expected:
        client.get(url=target)

    client.get(url='/last')
    assert wait_for_record(r'^/last$', 'access.log') is not None, 'last'

    for target, logged in expected.items():
        found = search_in_file(rf'^{target}$', 'access.log') is not None
        assert found == logged, target


def test_access_log_action(search_in_file, wait_for_record):
    load('empty')
    set_format('$uri')

    set_routes(
        {
            "main": [
                {
                    "match": {"uri": "/off"},
                    "action": {"return": 200, "access_log": False},
                },
                {
                    "match": {"uri": "/on"},
                    "action": {"return": 200, "access_log": True},
                },
                {
                    "match": {"uri": "/app_off"},
                    "action": {
                        "pass": "applications/empty",
                        "access_log": False,
                    },
                },
                {
                    "match": {"uri": "/proxy_off"},
                    "action": {
                        "proxy": "http://127.0.0.1:8080",
                        "rewrite": "/proxied",
                        "access_log": False,
                    },
                },
                {"action": {"return": 200}},
            ]
        }
    )

    check_logged(
        {
            '/off': False,
            '/on': True,
            '/app_off': False,
            '/unset': True,
        },
        search_in_file,
        wait_for_record,
    )

    # The proxied request is a request of its own.

    assert client.get(url='/proxy_off')['status'] == 200, 'proxy'
    assert wait_for_record(r'^/proxied$', 'access.log') is not None, 'peer'
    client.get(url='/after_proxy')
    assert wait_for_record(r'^/after_proxy$', 'access.log') is not None
    assert len(search_all(r'^/proxied$')) == 1, 'proxy off'


def search_all(pattern):
    with open(
        f'{option.temp_dir}/access.log', encoding='utf-8', errors='ignore'
    ) as log:
        return re.findall(pattern, log.read(), re.M)


def test_access_log_action_pass(search_in_file, wait_for_record):
    load('empty')
    set_format('$uri')

    inner = [
        {
            "match": {"uri": "*/on"},
            "action": {"return": 200, "access_log": True},
        },
        {"action": {"return": 200}},
    ]

    set_routes(
        {
            "main": [
                {
                    "match": {"uri": "/off/*"},
                    "action": {"pass": "routes/inner", "access_log": False},
                },
                {
                    "match": {"uri": "/off_var/*"},
                    "action": {
                        "pass": "routes/$arg_route",
                        "access_log": False,
                    },
                },
                {
                    "match": {"uri": "/no_match"},
                    "action": {"pass": "routes/empty", "access_log": False},
                },
                {"action": {"pass": "routes/inner"}},
            ],
            "inner": inner,
            "empty": [],
        }
    )

    # The last action that has the option decides.

    check_logged(
        {'/off/unset': False, '/off/on': True, '/no_match': False},
        search_in_file,
        wait_for_record,
    )

    assert client.get(url='/off_var/unset?route=inner')['status'] == 200
    assert client.get(url='/off_var/on?route=inner')['status'] == 200
    assert wait_for_record(r'^/off_var/on$', 'access.log') is not None
    assert search_in_file(r'^/off_var/unset$', 'access.log') is None


def test_access_log_action_fallback(
    search_in_file, temp_dir, wait_for_record
):
    load('empty')
    set_format('$uri')

    share = f'{temp_dir}/no_such_dir$uri'

    set_routes(
        {
            "main": [
                {
                    "match": {"uri": "/share_off"},
                    "action": {
                        "share": share,
                        "fallback": {"return": 200},
                        "access_log": False,
                    },
                },
                {
                    "match": {"uri": "/fallback_off"},
                    "action": {
                        "share": share,
                        "fallback": {"return": 200, "access_log": False},
                    },
                },
                {
                    "match": {"uri": "/fallback_on"},
                    "action": {
                        "share": share,
                        "fallback": {"return": 200, "access_log": True},
                        "access_log": False,
                    },
                },
                {
                    "match": {"uri": "/not_found"},
                    "action": {"share": share, "access_log": False},
                },
                {"action": {"return": 200}},
            ]
        }
    )

    check_logged(
        {
            '/share_off': False,
            '/fallback_off': False,
            '/fallback_on': True,
            '/not_found': False,
        },
        search_in_file,
        wait_for_record,
    )


def test_access_log_action_keepalive(search_in_file, wait_for_record):
    load('empty')
    set_format('$uri')

    set_routes(
        {
            "main": [
                {
                    "match": {"uri": "/off"},
                    "action": {"return": 200, "access_log": False},
                },
                {"action": {"return": 200}},
            ]
        }
    )

    # The option of one request is not kept for the next one.

    headers = {'Host': 'localhost', 'Connection': 'keep-alive'}

    (resp, sock) = client.get(
        url='/off', headers=headers, start=True, read_timeout=1
    )
    assert resp['status'] == 200, 'off'

    assert client.get(url='/next', sock=sock)['status'] == 200, 'next'

    assert wait_for_record(r'^/next$', 'access.log') is not None
    assert search_in_file(r'^/off$', 'access.log') is None


def test_access_log_action_invalid():
    load('empty')

    for value in ['false', 0, None, {}]:
        assert 'error' in client.conf(
            [{"action": {"return": 200, "access_log": value}}], 'routes'
        ), f'{value!r}'


def test_access_log_if_njs(require, search_in_file, wait_for_record):
    require({'modules': {'njs': 'any'}})

    load('empty')
    set_format('$uri')

    set_if('`${args.foo == \'1\'}`')

    assert client.get(url='/foo_2?foo=2')['status'] == 200
    assert client.get(url='/foo_1?foo=1')['status'] == 200

    assert wait_for_record(r'^/foo_1$', 'access.log') is not None
    assert search_in_file(r'^/foo_2$', 'access.log') is None


def test_access_log_if_njs_exception(
    require, search_in_file, skip_alert, wait_for_record
):
    require({'modules': {'njs': 'any'}})
    skip_alert(r'js exception')

    load('empty')
    set_format('$uri')

    # Without "x" in the query, "args.x" is undefined and the condition
    # throws.  An unrendered condition is not a true one, so the request
    # gets no record; the same expression in a route "match" ends the
    # request with a 500.
    set_if('`${args.x.length == 1}`')

    assert client.get(url='/throws')['status'] == 200
    assert client.get(url='/logged?x=a')['status'] == 200

    # "!" negates the value of a condition that renders.  It does not turn
    # the failure to render one into a record.
    set_if('!`${args.x.length == 1}`')

    assert client.get(url='/throws_negated')['status'] == 200
    assert client.get(url='/logged_negated?x=ab')['status'] == 200

    assert wait_for_record(r'^/logged$', 'access.log') is not None
    assert wait_for_record(r'^/logged_negated$', 'access.log') is not None

    assert search_in_file(r'^/throws$', 'access.log') is None
    assert search_in_file(r'^/throws_negated$', 'access.log') is None


def test_access_log_format_njs(require, search_in_file, wait_for_record):
    require({'modules': {'njs': 'any'}})

    load('empty')

    def check_format(log_format, expect, url='/'):
        set_format(log_format)

        assert client.get(url=url)['status'] == 200
        assert wait_for_record(expect, 'access.log') is not None, 'found'

    log_format = {
        'status': '$status',
        'uri': '`${vars.uri}`'
    }
    check_format(log_format, '{"status":"200","uri":"/"}')


@pytest.mark.parametrize(
    'log_format',
    [
        '`${vars.uri} ${args.x.length}`',
        {'uri': '`${vars.uri}`', 'x': '`${args.x.length}`'},
    ],
)
def test_access_log_njs_exception(
    log_format, require, search_in_file, skip_alert, wait_for_record
):
    require({'modules': {'njs': 'any'}})
    skip_alert(r'js exception')

    load('empty')
    set_format(log_format)

    # Without "x" in the query, "args.x" is undefined and the format throws.
    # The request gets no record, but it must still be closed: the client
    # asked for "Connection: close", so the server must close the socket.
    sock = client.get(url='/fail', no_recv=True)
    sock.settimeout(10)

    data = b''
    closed = False

    try:
        while True:
            part = sock.recv(4096)
            if not part:
                closed = True
                break

            data += part

    except TimeoutError:
        pass

    sock.close()

    assert data.startswith(b'HTTP/1.1 200 '), 'response sent'
    assert closed, 'connection closed after a failed access log format'

    assert client.get(url='/ok?x=abc')['status'] == 200
    assert wait_for_record(r'/ok', 'access.log') is not None
    assert search_in_file(r'/fail', 'access.log') is None


def test_access_log_incorrect(temp_dir, skip_alert):
    skip_alert(r'failed to apply new conf')

    assert 'error' in client.conf(
        f'{temp_dir}/blah/access.log',
        'access_log/path',
    ), 'access_log path incorrect'

    assert 'error' in client.conf(
        {
            'path': f'{temp_dir}/access.log',
            'format': '$remote_add',
        },
        'access_log',
    ), 'access_log format incorrect'

    assert 'error' in client.conf('$arg_', 'access_log/if')


def test_access_log_writes_a_large_record(wait_for_record):
    load('empty')

    # 1.37.1 has no record bound: the JSON object and the text format both
    # write a long record whole, and it is not counted as a loss.  The bound
    # and the per-field cap are 1.38 decisions.
    set_format({'big': '$header_x_big'})

    assert client.get(headers={'X-Big': 'a' * 5000})['status'] == 200

    assert wait_for_record(r'a{5000}', 'access.log') is not None, 'json'
    assert client.conf_get('/status')['access_log']['lost'] == 0

    set_format('$header_x_big')

    assert client.get(headers={'X-Big': 'b' * 5000})['status'] == 200

    assert wait_for_record(r'b{5000}', 'access.log') is not None, 'text'
    assert client.conf_get('/status')['access_log']['lost'] == 0


def test_access_log_marks_a_build_loss(require, wait_for_record, skip_alert):
    require({'modules': {'njs': 'any'}})

    load('empty')
    set_format('`${args.x.length}`')
    skip_alert(r'js exception:')

    # No "x": the template throws, so the record cannot be built.  The loss
    # is counted; the next good record writes the marker on its own line.
    assert client.get()['status'] == 200

    status = {}

    for _ in range(50):
        status = client.conf_get('/status')

        if status.get('access_log', {}).get('lost'):
            break

        time.sleep(0.1)

    assert status['access_log']['lost'] == 1, 'build failure counted'

    assert client.get(url='/?x=1')['status'] == 200

    assert (
        wait_for_record(r'#freeunit: lost 1 record\(s\)', 'access.log')
        is not None
    ), 'marker'
    assert wait_for_record(r'^1$', 'access.log') is not None, 'next record'

    # The marker comes first, where the lost record would have been, and a
    # record that was never written leaves no blank line.
    with open(f'{option.temp_dir}/access.log', 'rb') as f:
        assert f.read() == b'#freeunit: lost 1 record(s)\n1\n', 'marker first'


def test_access_log_status_absent():
    load('empty')

    assert 'success' in client.conf_delete('access_log')

    assert 'access_log' not in client.conf_get('/status')
    assert 'error' in client.conf_get('/status/access_log')


def test_access_log_counts_a_failed_write():
    load('empty')

    assert 'success' in client.conf(
        {'path': '/dev/full', 'format': '$request_uri'}, 'access_log'
    )

    assert client.get()['status'] == 200

    status = {}

    for _ in range(50):
        status = client.conf_get('/status')

        if status.get('access_log', {}).get('lost'):
            break

        time.sleep(0.1)

    assert status['access_log'] == {'path': '/dev/full', 'lost': 1}


def test_access_log_rate_limits_the_warning(findall):
    load('empty')

    assert 'success' in client.conf(
        {'path': '/dev/full', 'format': '$request_uri'}, 'access_log'
    )

    # The loss warning moderation is one static per router process, and the
    # log reader only sees text written after its previous read.  An earlier
    # test may have used the current moderation second, so cross the interval
    # before the first loss this test relies on.
    time.sleep(1.1)

    for _ in range(10):
        assert client.get()['status'] == 200

    status = {}

    for _ in range(50):
        status = client.conf_get('/status')

        if status.get('access_log', {}).get('lost') == 10:
            break

        time.sleep(0.1)

    assert status['access_log']['lost'] == 10, 'every loss is counted'

    time.sleep(0.1)

    first = len(findall(r'access log ".+": .+; the record is lost'))

    assert first >= 1, 'the first second warns'

    # Cross the moderation interval: a second loss after it must warn again.
    # With the old limit 0 the first message is allowed and every later one
    # is suppressed forever, so this assertion fails on the base code.

    time.sleep(1.2)

    assert client.get()['status'] == 200

    for _ in range(50):
        status = client.conf_get('/status')

        if status.get('access_log', {}).get('lost') == 11:
            break

        time.sleep(0.1)

    assert status['access_log']['lost'] == 11

    time.sleep(0.1)

    second = len(findall(r'access log ".+": .+; the record is lost'))

    assert (
        second == first + 1
    ), 'one warning per second, not one per lost record'
