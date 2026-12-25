# -*- coding: utf-8 -*-
import json
import shutil
import socket
import tempfile
from pathlib import Path

import pytest

from conftest import unit_run, unit_stop
from unit.applications.lang.python import ApplicationPython
from unit.option import option
from unit.status import Status
from unit import port as port_map

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()


@pytest.fixture(autouse=True)
def setup_method_fixture():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "match": {"method": "GET"},
                    "action": {"return": 200},
                }
            ],
            "applications": {},
        }
    ), 'routing configure'


def route(conf_route):
    return client.conf([conf_route], 'routes')


def route_match(match):
    assert 'success' in route(
        {"match": match, "action": {"return": 200}}
    ), 'route match configure'


def route_match_invalid(match):
    assert 'error' in route(
        {"match": match, "action": {"return": 200}}
    ), 'route match configure invalid'


def host(host_header, status):
    assert (
        client.get(headers={'Host': host_header, 'Connection': 'close'})[
            'status'
        ]
        == status
    ), 'match host'


def cookie(cookie_header, status):
    assert (
        client.get(
            headers={
                'Host': 'localhost',
                'Cookie': cookie_header,
                'Connection': 'close',
            },
        )['status']
        == status
    ), 'match cookie'


def test_routes_match_method_positive():
    assert client.get()['status'] == 200, 'GET'
    assert client.post()['status'] == 404, 'POST'


def test_routes_match_method_positive_many():
    route_match({"method": ["GET", "POST"]})

    assert client.get()['status'] == 200, 'GET'
    assert client.post()['status'] == 200, 'POST'
    assert client.delete()['status'] == 404, 'DELETE'


def test_routes_match_method_negative():
    route_match({"method": "!GET"})

    assert client.get()['status'] == 404, 'GET'
    assert client.post()['status'] == 200, 'POST'


def test_routes_match_method_negative_many():
    route_match({"method": ["!GET", "!POST"]})

    assert client.get()['status'] == 404, 'GET'
    assert client.post()['status'] == 404, 'POST'
    assert client.delete()['status'] == 200, 'DELETE'


def test_routes_match_method_wildcard_left():
    route_match({"method": "*ET"})

    assert client.get()['status'] == 200, 'GET'
    assert client.post()['status'] == 404, 'POST'


def test_routes_match_method_wildcard_right():
    route_match({"method": "GE*"})

    assert client.get()['status'] == 200, 'GET'
    assert client.post()['status'] == 404, 'POST'


def test_routes_match_method_wildcard_left_right():
    route_match({"method": "*GET*"})

    assert client.get()['status'] == 200, 'GET'
    assert client.post()['status'] == 404, 'POST'


def test_routes_match_method_wildcard():
    route_match({"method": "*"})

    assert client.get()['status'] == 200, 'GET'


def test_routes_match_invalid():
    route_match_invalid({"method": "**"})


def test_routes_match_valid():
    route_match({"method": "blah*"})
    route_match({"host": "*blah*blah"})
    route_match({"host": "blah*blah*blah"})
    route_match({"host": "blah*blah*"})


def test_routes_match_empty_exact():
    route_match({"uri": ""})
    assert client.get()['status'] == 404

    route_match({"uri": "/"})
    assert client.get()['status'] == 200
    assert client.get(url='/blah')['status'] == 404


def test_routes_match_negative():
    route_match({"uri": "!"})
    assert client.get()['status'] == 200

    route_match({"uri": "!*"})
    assert client.get()['status'] == 404

    route_match({"uri": "!/"})
    assert client.get()['status'] == 404
    assert client.get(url='/blah')['status'] == 200

    route_match({"uri": "!*blah"})
    assert client.get()['status'] == 200
    assert client.get(url='/bla')['status'] == 200
    assert client.get(url='/blah')['status'] == 404
    assert client.get(url='/blah1')['status'] == 200

    route_match({"uri": "!/blah*1*"})
    assert client.get()['status'] == 200
    assert client.get(url='/blah')['status'] == 200
    assert client.get(url='/blah1')['status'] == 404
    assert client.get(url='/blah12')['status'] == 404
    assert client.get(url='/blah2')['status'] == 200


def test_routes_match_wildcard_middle():
    route_match({"host": "ex*le"})

    host('example', 200)
    host('www.example', 404)
    host('example.com', 404)
    host('exampl', 404)


def test_routes_match_method_case_insensitive():
    route_match({"method": "get"})

    assert client.get()['status'] == 200, 'GET'


def test_routes_match_wildcard_left_case_insensitive():
    route_match({"method": "*get"})
    assert client.get()['status'] == 200, 'GET'

    route_match({"method": "*et"})
    assert client.get()['status'] == 200, 'GET'


def test_routes_match_wildcard_middle_case_insensitive():
    route_match({"method": "g*t"})

    assert client.get()['status'] == 200, 'GET'


def test_routes_match_wildcard_right_case_insensitive():
    route_match({"method": "get*"})
    assert client.get()['status'] == 200, 'GET'

    route_match({"method": "ge*"})
    assert client.get()['status'] == 200, 'GET'


def test_routes_match_wildcard_substring_case_insensitive():
    route_match({"method": "*et*"})

    assert client.get()['status'] == 200, 'GET'


def test_routes_match_wildcard_left_case_sensitive():
    route_match({"uri": "*blah"})

    assert client.get(url='/blah')['status'] == 200, '/blah'
    assert client.get(url='/BLAH')['status'] == 404, '/BLAH'


def test_routes_match_wildcard_middle_case_sensitive():
    route_match({"uri": "/b*h"})

    assert client.get(url='/blah')['status'] == 200, '/blah'
    assert client.get(url='/BLAH')['status'] == 404, '/BLAH'


def test_route_match_wildcards_ordered():
    route_match({"uri": "/a*x*y*"})

    assert client.get(url='/axy')['status'] == 200, '/axy'
    assert client.get(url='/ayx')['status'] == 404, '/ayx'


def test_route_match_wildcards_adjust_start():
    route_match({"uri": "/bla*bla*"})

    assert client.get(url='/bla_foo')['status'] == 404, '/bla_foo'


def test_route_match_wildcards_adjust_start_substr():
    route_match({"uri": "*bla*bla*"})

    assert client.get(url='/bla_foo')['status'] == 404, '/bla_foo'


def test_route_match_wildcards_adjust_end():
    route_match({"uri": "/bla*bla"})

    assert client.get(url='/foo_bla')['status'] == 404, '/foo_bla'


def test_routes_match_wildcard_right_case_sensitive():
    route_match({"uri": "/bla*"})

    assert client.get(url='/blah')['status'] == 200, '/blah'
    assert client.get(url='/BLAH')['status'] == 404, '/BLAH'


def test_routes_match_wildcard_substring_case_sensitive():
    route_match({"uri": "*bla*"})

    assert client.get(url='/blah')['status'] == 200, '/blah'
    assert client.get(url='/BLAH')['status'] == 404, '/BLAH'


def test_routes_match_many_wildcard_substrings_case_sensitive():
    route_match({"uri": "*a*B*c*"})

    assert client.get(url='/blah-a-B-c-blah')['status'] == 200
    assert client.get(url='/a-B-c')['status'] == 200
    assert client.get(url='/aBc')['status'] == 200
    assert client.get(url='/aBCaBbc')['status'] == 200
    assert client.get(url='/ABc')['status'] == 404


def test_routes_empty_regex(require):
    require({'modules': {'regex': True}})

    route_match({"uri": "~"})
    assert client.get(url='/')['status'] == 200, 'empty regexp'
    assert client.get(url='/anything')['status'] == 200, '/anything'

    route_match({"uri": "!~"})
    assert client.get(url='/')['status'] == 404, 'empty regexp 2'
    assert client.get(url='/nothing')['status'] == 404, '/nothing'


def test_routes_bad_regex(require):
    require({'modules': {'regex': True}})

    assert 'error' in route(
        {"match": {"uri": "~/bl[ah"}, "action": {"return": 200}}
    ), 'bad regex'

    status = route({"match": {"uri": "~(?R)?z"}, "action": {"return": 200}})
    if 'error' not in status:
        assert client.get(url='/nothing_z')['status'] == 500, '/nothing_z'

    status = route({"match": {"uri": "~((?1)?z)"}, "action": {"return": 200}})
    if 'error' not in status:
        assert client.get(url='/nothing_z')['status'] == 500, '/nothing_z'


def test_routes_regex_match_limit(require, wait_for_record, findall):
    require({'modules': {'regex': True}})

    # PCRE2 10.4x and PCRE 8.x try each split of the commas between the two
    # groups, about 2M steps.  They do not see that no "x" or "y" is in the
    # subject.
    route_match({"headers": {"x-blah": "~^(.*),(.*)[xy]$"}})

    assert (
        client.get(headers={'Host': 'localhost', 'X-Blah': ',' * 2000,
                            'Connection': 'close'})['status']
        == 500
    ), 'match limit'

    assert (
        wait_for_record(r'\[warn\].+reached the match limit on 2000 bytes')
        is not None
    ), 'match limit log'
    assert not findall(r',{64}'), 'no subject in the log'

    assert (
        client.get(headers={'Host': 'localhost', 'X-Blah': 'a,bx',
                            'Connection': 'close'})['status']
        == 200
    ), 'short subject'


def test_routes_regex_match_limit_unanchored(require, wait_for_record):
    require({'modules': {'regex': True}})

    # The library counts the steps from zero again at each start position.
    # This pattern takes about 8,000 steps at each of the first 976
    # positions, below the limit at each one.  The limit must stop the
    # whole match.
    route_match({"headers": {"x-blah": "~(?=a)(?:a|aa){0,12}[xy]"}})

    assert (
        client.get(headers={'Host': 'localhost', 'X-Blah': 'a' * 1000 + 'x',
                            'Connection': 'close'})['status']
        == 500
    ), 'match limit'

    assert (
        wait_for_record(r'\[warn\].+reached the match limit on 1001 bytes')
        is not None
    ), 'match limit log'

    assert (
        client.get(headers={'Host': 'localhost', 'X-Blah': 'aax',
                            'Connection': 'close'})['status']
        == 200
    ), 'short subject'


def test_routes_regex_match_limit_reuse(require, wait_for_record, findall):
    require({'modules': {'regex': True}})

    # One match object serves the whole router thread, reused across requests.
    # Pin one thread so the reuse and the once-per-pattern warning are
    # deterministic.
    assert 'success' in client.conf({"listen_threads": 1}, 'settings'), (
        'one listen thread'
    )

    # The distinctive 1500-byte subject keeps this test's warning apart from
    # the one in test_routes_regex_match_limit, which uses 2000 bytes.
    route_match({"headers": {"x-blah": "~^(.*),(.*)[xy]$"}})

    crafted = {'Host': 'localhost', 'X-Blah': ',' * 1500, 'Connection': 'close'}

    # A flood of crafted requests: each is a bounded 500, and the warning is
    # logged once for the pattern, not once per request, so the flood cannot
    # flood the log.
    for _ in range(20):
        assert client.get(headers=crafted)['status'] == 500, 'match limit'

    assert (
        wait_for_record(r'\[warn\].+reached the match limit on 1500 bytes')
        is not None
    ), 'match limit log'

    # A limit error must not poison the reused object: a normal request still
    # matches, and a non-matching one is still rejected.
    assert (
        client.get(headers={'Host': 'localhost', 'X-Blah': 'a,bx',
                            'Connection': 'close'})['status']
        == 200
    ), 'match after a limit'

    assert (
        client.get(headers={'Host': 'localhost', 'X-Blah': 'nope',
                            'Connection': 'close'})['status']
        == 404
    ), 'non-match after a limit'

    assert (
        len(findall(r'reached the match limit on 1500 bytes')) == 1
    ), 'warn once per pattern'


def test_routes_match_regex_captures(require):
    require({'modules': {'regex': True}})

    # Capturing groups exercise the PCRE2 match ovector; the matcher
    # must pass a non-zero ovector size (a zero size is undefined per
    # PCRE2) and still return a correct boolean match.
    route_match({"uri": "~^/(foo|bar)/([0-9]+)$"})

    assert client.get(url='/foo/123')['status'] == 200, 'capture foo'
    assert client.get(url='/bar/9')['status'] == 200, 'capture bar'
    assert client.get(url='/baz/1')['status'] == 404, 'capture miss'
    assert client.get(url='/foo/x')['status'] == 404, 'capture non-digit'
    assert client.get(url='/foo/')['status'] == 404, 'capture empty'


def test_routes_match_regex_case_sensitive(require):
    require({'modules': {'regex': True}})

    route_match({"uri": "~/bl[ah]"})

    assert client.get(url='/rlah')['status'] == 404, '/rlah'
    assert client.get(url='/blah')['status'] == 200, '/blah'
    assert client.get(url='/blh')['status'] == 200, '/blh'
    assert client.get(url='/BLAH')['status'] == 404, '/BLAH'


def test_routes_match_regex_negative_case_sensitive(require):
    require({'modules': {'regex': True}})

    route_match({"uri": "!~/bl[ah]"})

    assert client.get(url='/rlah')['status'] == 200, '/rlah'
    assert client.get(url='/blah')['status'] == 404, '/blah'
    assert client.get(url='/blh')['status'] == 404, '/blh'
    assert client.get(url='/BLAH')['status'] == 200, '/BLAH'


def regex_utf():
    # "\\x{43f}" is a valid code point only in UTF mode.  PCRE2 with
    # Unicode support compiles patterns in UTF mode; PCRE 1 matches bytes
    # and rejects the pattern.
    return 'success' in route(
        {"match": {"uri": "~^/\\x{43f}$"}, "action": {"return": 200}}
    )


def test_routes_match_regex_utf8(require, wait_for_record, findall):
    require({'modules': {'regex': True}})

    if not regex_utf():
        pytest.skip('PCRE 1 or PCRE2 without Unicode support matches bytes')

    assert client.get(url='/%D0%BF')['status'] == 200, 'code point'
    assert client.get(url='/%D0%B0')['status'] == 404, 'other code point'

    route_match({"uri": "~^/.$"})
    assert client.get(url='/%D0%BF')['status'] == 200, 'dot'
    assert client.get(url='/%D0%BF%D0%BF')['status'] == 404, 'dot two'

    route_match({"uri": "~^/[а-я]+$"})
    assert client.get(url='/%D0%BF%D1%8F')['status'] == 200, 'class'
    assert client.get(url='/%D0%BFz')['status'] == 404, 'class miss'

    # A subject with invalid UTF-8 matches bytes, as before UTF mode.
    route_match({"uri": "~^/.*$"})
    assert client.get(url='/%FF')['status'] == 200, 'invalid uri'
    assert client.get(url='/a')['status'] == 200, 'valid uri'

    route_match({"headers": {"x-blah": "~^a.*$"}})
    assert (
        client.http(
            b'GET / HTTP/1.1\r\nHost: localhost\r\nX-Blah: a\xff\r\n'
            b'Connection: close\r\n\r\n',
            raw=True,
            encoding='latin-1',
        )['status']
        == 200
    ), 'invalid header'

    # "\\xff" is the code point U+00FF on valid UTF-8, and the byte FF on
    # a subject that is not valid UTF-8.
    route_match({"uri": "~^/\\xff$"})
    assert client.get(url='/%C3%BF')['status'] == 200, 'escape code point'
    assert client.get(url='/%FF')['status'] == 200, 'escape byte'

    # A pattern that is valid only in UTF mode has no byte-mode twin, so a
    # subject that is not valid UTF-8 fails the request.
    route_match({"uri": "~^/\\x{43f}$"})
    assert client.get(url='/%D0%BF')['status'] == 200, 'UTF-only pattern'
    assert client.get(url='/%FF')['status'] == 500, 'UTF-only invalid'

    # "(*UTF)" sets UTF mode in the pattern, so its twin matches in UTF mode
    # too, and an invalid byte fails the request, as before.
    route_match({"uri": "~(*UTF)^/.*$"})
    assert client.get(url='/a')['status'] == 200, '(*UTF) valid'
    assert client.get(url='/%FF')['status'] == 500, '(*UTF) invalid'

    # A class of bytes such as "[\\x80-\\xff]" is a class of code points
    # U+0080 to U+00FF, so it no longer matches a Cyrillic path.
    route_match({"uri": "~^/[\\x80-\\xff]+$"})
    assert client.get(url='/%D0%BF')['status'] == 404, 'byte class'
    assert client.get(url='/%C3%BF')['status'] == 200, 'byte class U+00FF'

    # "\\xc3\\xa9" is U+00C3 U+00A9, not the UTF-8 bytes of U+00E9, and a
    # notice at load says so.
    route_match({"uri": "~^/caf\\xc3\\xa9$"})
    assert (
        wait_for_record(r'\[notice\].+has a byte escape at offset 5')
        is not None
    ), 'byte escape notice'
    assert client.get(url='/caf%C3%A9')['status'] == 404, 'UTF-8 bytes'
    assert client.get(url='/caf%C3%83%C2%A9')['status'] == 200, 'code points'

    # "\\x{c3}\\x{a9}" too, and a leading zero does not hide it.
    route_match({"uri": "~^/caf\\x{c3}\\x{0a9}$"})
    assert (
        wait_for_record(r'regex "\^/caf\\x\{c3\}.+byte escape at offset 5')
        is not None
    ), 'braced byte escape notice'
    assert client.get(url='/caf%C3%A9')['status'] == 404, 'braced UTF-8 bytes'

    # With "(*UTF)" "\\xe9" was a code point before UTF mode too, so there
    # is no notice for it.
    route_match({"uri": "~(*UTF)^/caf\\xe9$"})
    assert client.get(url='/caf%C3%A9')['status'] == 200, '(*UTF) escape'
    assert not findall(r'regex "\(\*UTF\).+has a byte escape'), '(*UTF) notice'


def test_routes_match_regex_deny_invalid_utf8(require):
    require({'modules': {'regex': True}})

    assert 'success' in client.conf(
        [
            {"match": {"uri": "~^/admin/.*$"}, "action": {"return": 403}},
            {"action": {"return": 200}},
        ],
        'routes',
    )

    assert client.get(url='/admin/a')['status'] == 403, 'admin'
    assert client.get(url='/a')['status'] == 200, 'other'

    # An invalid byte must not let a client skip the deny rule.
    assert client.get(url='/admin/%FF')['status'] == 403, 'invalid byte'
    assert client.get(url='/admin/%D0%BF%FF')['status'] == 403, 'mixed'


def test_routes_match_regex_negative_invalid_utf8(require):
    require({'modules': {'regex': True}})

    assert 'success' in client.conf(
        [
            {"match": {"uri": "!~^/admin/.*$"}, "action": {"return": 200}},
            {"action": {"return": 403}},
        ],
        'routes',
    )

    assert client.get(url='/admin/a')['status'] == 403, 'admin'
    assert client.get(url='/a')['status'] == 200, 'other'
    assert client.get(url='/admin/%FF')['status'] == 403, 'invalid byte'


def raw_status(request):
    return client.http(request, raw=True, encoding='latin-1')['status']


def test_routes_match_regex_utf8_many_routes(require):
    require({'modules': {'regex': True}})

    if not regex_utf():
        pytest.skip('PCRE 1 or PCRE2 without Unicode support matches bytes')

    # The UTF-8 check of a path, a host or a query runs once per request.
    # The other routes use its result.  "." matches one character of a
    # valid subject, and one byte of an invalid subject, so a wrong result
    # changes the status.
    misses = [
        "~^/x",
        "~\\.php$",
        "~^/api/",
        "~(?i)^/static/",
        "~/[0-9]+$",
        "~^/admin",
        "~\\.(css|js)$",
        "~^/[a-z]+/$",
    ]

    assert 'success' in client.conf(
        [{"match": {"uri": m}, "action": {"return": 410}} for m in misses]
        + [
            {"match": {"uri": "~^/[^/]+/.$"}, "action": {"return": 200}},
            {"action": {"return": 204}},
        ],
        'routes',
    )

    p6 = '%D0%BF%D1%80%D0%B8%D0%B2%D0%B5%D1%82'

    assert client.get(url=f'/{p6}/%D0%BF')['status'] == 200, 'Cyrillic'
    assert client.get(url=f'/{p6}/%FF')['status'] == 200, 'invalid byte'
    assert client.get(url=f'/{p6}/%D0%BF%D0%BF')['status'] == 204, 'two'
    assert client.get(url='/abc/d')['status'] == 200, 'ASCII'

    assert 'success' in client.conf(
        [{"match": {"query": m}, "action": {"return": 410}} for m in misses]
        + [
            {"match": {"query": "~^.=.$"}, "action": {"return": 200}},
            {"action": {"return": 204}},
        ],
        'routes',
    )

    assert client.get(url='/?%D0%BF=%D0%BF')['status'] == 200, 'query'
    assert client.get(url='/?%FF=%FF')['status'] == 200, 'query invalid'
    assert client.get(url='/?%D0%BF%D0%BF=a')['status'] == 204, 'query two'

    assert 'success' in client.conf(
        [{"match": {"host": m}, "action": {"return": 410}} for m in misses]
        + [
            {"match": {"host": "~^.\\.x$"}, "action": {"return": 200}},
            {"action": {"return": 204}},
        ],
        'routes',
    )

    req = b'GET / HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n'

    assert raw_status(req % b'\xd0\xbf.x') == 200, 'host'
    assert raw_status(req % b'\xff.x') == 200, 'host invalid'
    assert raw_status(req % b'\xd0\xbf\xd0\xbf.x') == 204, 'host two'


def test_routes_match_regex_utf8_byte_only(require):
    require({'modules': {'regex': True}})

    if not regex_utf():
        pytest.skip('PCRE 1 or PCRE2 without Unicode support matches bytes')

    # "\C" in a lookbehind is an error in UTF mode, so the second pattern
    # matches bytes.  It must not use the result that the first pattern
    # kept for the path.
    assert 'success' in client.conf(
        [
            {"match": {"uri": "~^/x"}, "action": {"return": 410}},
            {"match": {"uri": "~(?<=\\C)b$"}, "action": {"return": 200}},
            {"action": {"return": 204}},
        ],
        'routes',
    )

    assert client.get(url='/%FFb')['status'] == 200, 'invalid byte'
    assert client.get(url='/%D0%BFb')['status'] == 200, 'UTF-8'
    assert client.get(url='/%FFc')['status'] == 204, 'no match'


def test_routes_match_regex_utf8_rewrite(require):
    require({'modules': {'regex': True}})

    if not regex_utf():
        pytest.skip('PCRE 1 or PCRE2 without Unicode support matches bytes')

    # A regex tests the path before and after a rewrite.  The UTF-8 check
    # result of the old path must not be used for the new path.
    def rewrite(src, dst):
        return {
            "match": {"uri": src},
            "action": {"rewrite": dst, "pass": "routes/second"},
        }

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes/main"}},
            "routes": {
                "main": [
                    {"match": {"uri": "~^/x"}, "action": {"return": 410}},
                    rewrite("/a1", "/%D0%BF"),
                    rewrite("/a2", "/%FF"),
                    rewrite("/%D0%BF%D0%BF", "/%FF"),
                    rewrite("/%FF%FF", "/%D0%BF"),
                    {"action": {"return": 404}},
                ],
                "second": [
                    {"match": {"uri": "~^/x"}, "action": {"return": 410}},
                    {"match": {"uri": "~^/.$"}, "action": {"return": 200}},
                    {"action": {"return": 204}},
                ],
            },
            "applications": {},
        }
    ), 'rewrite configure'

    assert client.get(url='/a1')['status'] == 200, 'ASCII to UTF-8'
    assert client.get(url='/a2')['status'] == 200, 'ASCII to invalid'
    assert client.get(url='/%D0%BF%D0%BF')['status'] == 200, 'UTF-8 to invalid'
    assert client.get(url='/%FF%FF')['status'] == 200, 'invalid to UTF-8'


def test_routes_pass_encode():
    python_dir = f'{option.test_dir}/python'

    def check_pass(path, name):
        assert 'success' in client.conf(
            {
                "listeners": {"*:8080": {"pass": f'applications/{path}'}},
                "applications": {
                    name: {
                        "type": client.get_application_type(),
                        "processes": {"spare": 0},
                        "path": f'{python_dir}/empty',
                        "working_directory": f'{python_dir}/empty',
                        "module": "wsgi",
                    }
                },
            }
        )

        assert client.get()['status'] == 200

    check_pass("%25", "%")
    check_pass("blah%2Fblah", "blah/blah")
    check_pass("%2Fblah%2F%2Fblah%2F", "/blah//blah/")
    check_pass("%20blah%252Fblah%7E", " blah%2Fblah~")

    def check_pass_error(path, name):
        assert 'error' in client.conf(
            {
                "listeners": {"*:8080": {"pass": f'applications/{path}'}},
                "applications": {
                    name: {
                        "type": client.get_application_type(),
                        "processes": {"spare": 0},
                        "path": f'{python_dir}/empty',
                        "working_directory": f'{python_dir}/empty',
                        "module": "wsgi",
                    }
                },
            }
        )

    check_pass_error("%", "%")
    check_pass_error("%1", "%1")


def test_routes_absent():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8081": {"pass": "applications/empty"}},
            "applications": {
                "empty": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "path": f'{option.test_dir}/python/empty',
                    "working_directory": f'{option.test_dir}/python/empty',
                    "module": "wsgi",
                }
            },
        }
    )

    assert client.get(port=8081)['status'] == 200, 'routes absent'


def test_routes_pass_invalid():
    assert 'error' in client.conf(
        {"pass": "routes/blah"}, 'listeners/*:8080'
    ), 'routes invalid'


def test_route_empty():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes/main"}},
            "routes": {"main": []},
            "applications": {},
        }
    ), 'route empty configure'

    assert client.get()['status'] == 404, 'route empty'


def test_routes_route_empty():
    assert 'success' in client.conf(
        {}, 'listeners'
    ), 'routes empty listeners configure'

    assert 'success' in client.conf({}, 'routes'), 'routes empty configure'


def test_routes_route_match_absent():
    assert 'success' in client.conf(
        [{"action": {"return": 200}}], 'routes'
    ), 'route match absent configure'

    assert client.get()['status'] == 200, 'route match absent'


def test_routes_route_action_absent(skip_alert):
    skip_alert(r'failed to apply new conf')

    assert 'error' in client.conf(
        [{"match": {"method": "GET"}}], 'routes'
    ), 'route pass absent configure'


def test_routes_route_pass():
    assert 'success' in client.conf(
        {
            "applications": {
                "app": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "path": "/app",
                    "module": "wsgi",
                }
            },
            "upstreams": {
                "one": {
                    "servers": {
                        "127.0.0.1:8081": {},
                        "127.0.0.1:8082": {},
                    },
                },
                "two": {
                    "servers": {
                        "127.0.0.1:8081": {},
                        "127.0.0.1:8082": {},
                    },
                },
            },
        }
    )

    assert 'success' in client.conf([{"action": {"pass": "routes"}}], 'routes')
    assert 'success' in client.conf(
        [{"action": {"pass": "applications/app"}}], 'routes'
    )
    assert 'success' in client.conf(
        [{"action": {"pass": "upstreams/one"}}], 'routes'
    )


def test_routes_route_pass_absent():
    assert 'error' in client.conf(
        [{"match": {"method": "GET"}, "action": {}}], 'routes'
    ), 'route pass absent configure'


def test_routes_route_pass_invalid():
    assert 'success' in client.conf(
        {
            "applications": {
                "app": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "path": "/app",
                    "module": "wsgi",
                }
            },
            "upstreams": {
                "one": {
                    "servers": {
                        "127.0.0.1:8081": {},
                        "127.0.0.1:8082": {},
                    },
                },
                "two": {
                    "servers": {
                        "127.0.0.1:8081": {},
                        "127.0.0.1:8082": {},
                    },
                },
            },
        }
    )

    assert 'error' in client.conf(
        [{"action": {"pass": "blah"}}], 'routes'
    ), 'route pass invalid'
    assert 'error' in client.conf(
        [{"action": {"pass": "routes/blah"}}], 'routes'
    ), 'route pass routes invalid'
    assert 'error' in client.conf(
        [{"action": {"pass": "applications/blah"}}], 'routes'
    ), 'route pass applications invalid'
    assert 'error' in client.conf(
        [{"action": {"pass": "upstreams/blah"}}], 'routes'
    ), 'route pass upstreams invalid'


def test_routes_action_unique(temp_dir):
    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {"pass": "routes"},
                "*:8081": {"pass": "applications/app"},
            },
            "routes": [{"action": {"proxy": "http://127.0.0.1:8081"}}],
            "applications": {
                "app": {
                    "type": client.get_application_type(),
                    "processes": {"spare": 0},
                    "path": "/app",
                    "module": "wsgi",
                }
            },
        }
    )

    assert 'error' in client.conf(
        {"proxy": "http://127.0.0.1:8081", "share": temp_dir},
        'routes/0/action',
    ), 'proxy share'
    assert 'error' in client.conf(
        {
            "proxy": "http://127.0.0.1:8081",
            "pass": "applications/app",
        },
        'routes/0/action',
    ), 'proxy pass'
    assert 'error' in client.conf(
        {"share": temp_dir, "pass": "applications/app"},
        'routes/0/action',
    ), 'share pass'


def test_routes_rules_two():
    assert 'success' in client.conf(
        [
            {"match": {"method": "GET"}, "action": {"return": 200}},
            {"match": {"method": "POST"}, "action": {"return": 201}},
        ],
        'routes',
    ), 'rules two configure'

    assert client.get()['status'] == 200, 'rules two match first'
    assert client.post()['status'] == 201, 'rules two match second'


def test_routes_two():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes/first"}},
            "routes": {
                "first": [
                    {
                        "match": {"method": "GET"},
                        "action": {"pass": "routes/second"},
                    }
                ],
                "second": [
                    {
                        "match": {"host": "localhost"},
                        "action": {"return": 200},
                    }
                ],
            },
            "applications": {},
        }
    ), 'routes two configure'

    assert client.get()['status'] == 200, 'routes two'


def test_routes_match_host_positive():
    route_match({"host": "localhost"})

    assert client.get()['status'] == 200, 'localhost'
    host('localhost.', 200)
    host('localhost.', 200)
    host('.localhost', 404)
    host('www.localhost', 404)
    host('localhost1', 404)


@pytest.mark.skip('not yet')
def test_routes_match_host_absent():
    route_match({"host": "localhost"})

    assert (
        client.get(headers={'Connection': 'close'})['status'] == 400
    ), 'match host absent'


def test_routes_match_host_ipv4():
    route_match({"host": "127.0.0.1"})

    host('127.0.0.1', 200)
    host('127.0.0.1:8080', 200)


def test_routes_match_host_ipv6():
    route_match({"host": "[::1]"})

    host('[::1]', 200)
    host('[::1]:8080', 200)


def test_routes_match_host_positive_many():
    route_match({"host": ["localhost", "example.com"]})

    assert client.get()['status'] == 200, 'localhost'
    host('example.com', 200)


def test_routes_match_host_positive_and_negative():
    route_match({"host": ["*example.com", "!www.example.com"]})

    assert client.get()['status'] == 404, 'localhost'
    host('example.com', 200)
    host('www.example.com', 404)
    host('!www.example.com', 200)


def test_routes_match_host_positive_and_negative_wildcard():
    route_match({"host": ["*example*", "!www.example*"]})

    host('example.com', 200)
    host('www.example.com', 404)


def test_routes_match_host_case_insensitive():
    route_match({"host": "Example.com"})

    host('example.com', 200)
    host('EXAMPLE.COM', 200)


def test_routes_match_host_idn():
    # A Unicode host pattern matches the punycode form a client sends.
    route_match({"host": "münchen.example"})

    host('xn--mnchen-3ya.example', 200)
    host('XN--MNCHEN-3YA.EXAMPLE', 200)
    host('xn--mnchen-3ya.example:8080', 200)
    host('xn--mnchen-3ya.example.', 200)
    host('muenchen.example', 404)
    host('www.xn--mnchen-3ya.example', 404)

    # A raw UTF-8 Host, which no browser sends, no longer matches by
    # byte equality: the pattern is stored in punycode.
    host('münchen.example', 404)


def test_routes_match_host_idn_ascii_case():
    route_match({"host": "München.Example"})

    host('xn--mnchen-3ya.example', 200)


def test_routes_match_host_idn_punycode():
    route_match({"host": "xn--mnchen-3ya.example"})

    host('xn--mnchen-3ya.example', 200)
    host('XN--MNCHEN-3YA.example', 200)


def test_routes_match_host_idn_mixed_labels():
    route_match({"host": "münchen.xn--e1afmkfd.example"})

    host('xn--mnchen-3ya.xn--e1afmkfd.example', 200)
    host('xn--mnchen-3ya.example', 404)


def test_routes_match_host_idn_wildcard():
    route_match({"host": "*.münchen.example"})

    host('www.xn--mnchen-3ya.example', 200)
    host('a.b.xn--mnchen-3ya.example', 200)
    host('xn--mnchen-3ya.example', 404)

    route_match({"host": "münchen.*"})

    host('xn--mnchen-3ya.example', 200)
    host('xn--mnchen-3ya.test', 200)
    host('www.xn--mnchen-3ya.example', 404)


def test_routes_match_host_idn_negative():
    route_match({"host": ["*.example", "!münchen.example"]})

    host('www.example', 200)
    host('xn--mnchen-3ya.example', 404)


def test_routes_match_host_idn_invalid():
    # A wildcard inside a non-ASCII label cannot be converted.
    route_match_invalid({"host": "mün*chen.example"})
    route_match_invalid({"host": "*ünchen.example"})
    route_match_invalid({"host": "münchen*.example"})
    route_match_invalid({"host": "!mün*chen.example"})

    # A label over 63 bytes in punycode.
    route_match_invalid({"host": "ü" * 60 + ".example"})

    # The same labels are fine when the wildcard is a label of its own.
    route_match({"host": "*.münchen.example"})


def test_routes_match_host_idn_not_nfc(wait_for_record):
    # An uppercase non-ASCII letter or an NFD form is accepted, but its
    # punycode form is not the one a browser sends, so a warning is logged.
    route_match({"host": "MÜNCHEN.example"})

    assert wait_for_record(
        r'\[warn\].+the "host" pattern "MÜNCHEN.example" is matched as '
        r'"xn--MNCHEN-psa.example"'
    ), 'uppercase warning'
    host('xn--mnchen-3ya.example', 404)

    route_match({"host": "mu\u0308nchen.example"})

    assert wait_for_record(
        r'\[warn\].+the "host" pattern "mu\u0308nchen.example" is matched as '
        r'"xn--munchen-gie.example"'
    ), 'nfd warning'
    host('xn--mnchen-3ya.example', 404)


def test_routes_match_host_idn_stored(
    requires_restart, wait_for_record, monkeypatch
):
    """Earlier versions accepted a "*" inside a non-ASCII label.  unitd
    still loads a stored configuration with one, warns, and compares the
    pattern as written.  An update through the API is refused until the
    pattern is corrected."""

    routes = [
        {"match": {"host": "mün*chen.example"}, "action": {"return": 200}},
        {"match": {"host": "!mün*chen.example"}, "action": {"return": 403}},
    ]
    conf = client.conf_get()
    conf['routes'] = routes

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    (statedir / 'conf.json').write_text(json.dumps(conf))

    monkeypatch.setattr(Status, '_check_zeros', lambda: None)

    try:
        unit_run(state_dir=str(statedir))

        assert client.conf_get('routes') == routes, 'stored configuration'

        assert wait_for_record(
            r'\[warn\].+the restored configuration has the "host" pattern '
            r'"mün\*chen.example", which cannot be converted to punycode'
        ), 'validator warning'
        assert wait_for_record(
            r'\[warn\].+the "host" pattern "mün\*chen.example" cannot be '
            r'converted to punycode: .+  It is compared as written'
        ), 'router warning'

        # As in earlier versions, a byte compare of the raw UTF-8 Host.
        host('münXchen.example', 200)
        host('example', 403)

        resp = client.conf(routes, 'routes')
        assert 'error' in resp, 'update refused'

        routes[0]['match']['host'] = '*chen.example'
        routes[1]['match']['host'] = '!*chen.example'
        assert 'success' in client.conf(routes, 'routes'), 'update'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def test_routes_source_malformed_stored(
    requires_restart, wait_for_record, monkeypatch
):
    """Earlier versions accepted a malformed IPv4 address with a prefix below
    32.  unitd still loads a stored configuration with one, warns, and matches
    the same addresses as before.  The pattern does not stop an update of
    another part of the configuration, and it can be corrected."""

    routes = [
        {"match": {"source": "10.0.0/8"}, "action": {"return": 403}},
        {"match": {"destination": "192.168/16"}, "action": {"return": 403}},
        {"match": {"source": "!10.0.0/8"}, "action": {"return": 200}},
    ]
    conf = client.conf_get()
    conf['routes'] = routes

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    (statedir / 'conf.json').write_text(json.dumps(conf))

    monkeypatch.setattr(Status, '_check_zeros', lambda: None)

    try:
        unit_run(state_dir=str(statedir))

        assert client.conf_get('routes') == routes, 'stored configuration'

        for pattern in ('10.0.0/8', '192.168/16', '!10.0.0/8'):
            assert wait_for_record(
                r'\[warn\].+the restored configuration has the address '
                rf'pattern "{pattern}", which is not a valid IPv4 address'
            ), pattern

        assert client.get()['status'] == 200, 'served'

        assert 'success' in client.conf(
            {"http": {"idle_timeout": 60}}, 'settings'
        ), 'update of another part'
        assert 'success' in client.conf_post(
            {"match": {"uri": "/new"}, "action": {"return": 204}}, 'routes'
        ), 'new route'
        assert len(client.conf_get('routes')) == 4, 'new route stored'
        assert 'success' in client.conf_delete('routes/3'), 'delete'
        assert 'success' in client.conf(routes, 'routes'), 'same routes'

        assert client.get()['status'] == 200, 'served after the updates'

        routes[0]['match']['source'] = '10.0.0.0/8'
        routes[1]['match']['destination'] = '192.168.0.0/16'
        routes[2]['match']['source'] = '!10.0.0.0/8'
        assert 'success' in client.conf(routes, 'routes'), 'update'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def test_routes_source_malformed(wait_for_record):
    """Earlier versions accepted a malformed IPv4 address with a prefix below
    32 in the control API.  A container that applies its configuration at
    each start depends on it, so the API accepts such a pattern with a
    warning, and it matches the same addresses as before."""

    assert 'success' in client.conf(
        {
            "*:8080": {
                "pass": "routes",
                "client_ip": {
                    "header": "X-Forwarded-For",
                    "source": ["127.0.0.1"],
                },
            }
        },
        'listeners',
    )

    def status(addr):
        return client.get(
            headers={
                'Host': 'localhost',
                'X-Forwarded-For': addr,
                'Connection': 'close',
            }
        )['status']

    route_match({"source": "10.0.0/8"})
    assert wait_for_record(
        r'\[warn\].+the configuration has the address pattern "10.0.0/8", '
        r'which is not a valid IPv4 address'
    ), 'warning'

    # The mask is applied to INADDR_NONE: this is 255.0.0.0/8.
    assert status('10.1.2.3') == 404, 'as before'
    assert status('255.1.2.3') == 200, 'as before 2'

    route_match({"source": "!10.0.0/8"})
    assert status('10.1.2.3') == 200, 'negative'

    route_match({"destination": "192.168/16"})
    assert client.get()['status'] == 404, 'destination'

    # A valid address is still required with the prefix 32.
    route_match_invalid({"source": "10.0.0/32"})

    assert 'success' in client.conf(
        {
            "*:8080": {
                "pass": "routes",
                "client_ip": {
                    "header": "X-Forwarded-For",
                    "source": ["10.0.0/8"],
                },
            }
        },
        'listeners',
    ), 'client_ip source'


def test_routes_match_host_port():
    route_match({"host": "example.com"})

    host('example.com:8080', 200)
    host('example.com.:8080', 200)
    host('example.com.:8.0', 200)


def test_routes_match_host_empty():
    route_match({"host": ""})

    host('', 400)
    host('.', 400)
    assert (
        client.get(http_10=True, headers={})['status'] == 200
    ), 'match host empty 2'
    assert (
        client.get(headers={})['status'] == 200
    ), 'match host empty, no Host, 1.1'
    assert client.get()['status'] == 404, 'match host empty 3'


def test_routes_match_uri_positive():
    route_match({"uri": ["/blah", "/slash/"]})

    assert client.get()['status'] == 404, '/'
    assert client.get(url='/blah')['status'] == 200, '/blah'
    assert client.get(url='/blah#foo')['status'] == 200, '/blah#foo'
    assert client.get(url='/blah?var')['status'] == 200, '/blah?var'
    assert client.get(url='//blah')['status'] == 200, '//blah'
    assert client.get(url='/slash/foo/../')['status'] == 200, 'relative'
    assert client.get(url='/slash/./')['status'] == 200, '/slash/./'
    assert client.get(url='/slash//.//')['status'] == 200, 'adjacent slashes'
    assert client.get(url='/%')['status'] == 400, 'percent'
    assert client.get(url='/%1')['status'] == 400, 'percent digit'
    assert client.get(url='/%A')['status'] == 400, 'percent letter'
    assert client.get(url='/slash/.?args')['status'] == 200, 'dot args'
    assert client.get(url='/slash/.#frag')['status'] == 200, 'dot frag'
    assert client.get(url='/slash/foo/..?args')['status'] == 200, 'dot dot args'
    assert client.get(url='/slash/foo/..#frag')['status'] == 200, 'dot dot frag'
    assert client.get(url='/slash/.')['status'] == 200, 'trailing dot'
    assert client.get(url='/slash/foo/..')['status'] == 200, 'trailing dot dot'


def test_routes_match_uri_case_sensitive():
    route_match({"uri": "/BLAH"})

    assert client.get(url='/blah')['status'] == 404, '/blah'
    assert client.get(url='/BlaH')['status'] == 404, '/BlaH'
    assert client.get(url='/BLAH')['status'] == 200, '/BLAH'


def test_routes_match_uri_normalize():
    route_match({"uri": "/blah"})

    assert client.get(url='/%62%6c%61%68')['status'] == 200, 'normalize'


def test_routes_match_uri_encoded_pattern():
    # The configured pattern is percent-decoded at compile time the same
    # way the request URI is decoded by the parser, so an encoded pattern
    # must match the equivalent plain-text request and vice versa.
    route_match({"uri": "/%62lah"})
    assert client.get(url='/blah')['status'] == 200, 'encoded pattern exact'
    assert client.get(url='/%62lah')['status'] == 200, 'encoded pattern encoded'
    assert client.get(url='/xlah')['status'] == 404, 'encoded pattern miss'

    route_match({"uri": "/%62*"})
    assert client.get(url='/blah')['status'] == 200, 'encoded prefix'
    assert client.get(url='/xlah')['status'] == 404, 'encoded prefix miss'


def test_routes_match_empty_array():
    route_match({"uri": []})

    assert client.get(url='/blah')['status'] == 200, 'empty array'


def test_routes_reconfigure():
    assert 'success' in client.conf([], 'routes'), 'redefine'
    assert client.get()['status'] == 404, 'redefine request'

    assert 'success' in client.conf(
        [{"action": {"return": 200}}], 'routes'
    ), 'redefine 2'
    assert client.get()['status'] == 200, 'redefine request 2'

    assert 'success' in client.conf([], 'routes'), 'redefine 3'
    assert client.get()['status'] == 404, 'redefine request 3'

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes/main"}},
            "routes": {"main": [{"action": {"return": 200}}]},
            "applications": {},
        }
    ), 'redefine 4'
    assert client.get()['status'] == 200, 'redefine request 4'

    assert 'success' in client.conf_delete('routes/main/0'), 'redefine 5'
    assert client.get()['status'] == 404, 'redefine request 5'

    assert 'success' in client.conf_post(
        {"action": {"return": 200}}, 'routes/main'
    ), 'redefine 6'
    assert client.get()['status'] == 200, 'redefine request 6'

    assert 'error' in client.conf(
        {"action": {"return": 200}}, 'routes/main/2'
    ), 'redefine 7'
    assert 'success' in client.conf(
        {"action": {"return": 201}}, 'routes/main/1'
    ), 'redefine 8'

    assert len(client.conf_get('routes/main')) == 2, 'redefine conf 8'
    assert client.get()['status'] == 200, 'redefine request 8'


def test_routes_edit():
    route_match({"method": "GET"})

    assert client.get()['status'] == 200, 'routes edit GET'
    assert client.post()['status'] == 404, 'routes edit POST'

    assert 'success' in client.conf_post(
        {"match": {"method": "POST"}, "action": {"return": 200}},
        'routes',
    ), 'routes edit configure 2'
    assert 'GET' == client.conf_get(
        'routes/0/match/method'
    ), 'routes edit configure 2 check'
    assert 'POST' == client.conf_get(
        'routes/1/match/method'
    ), 'routes edit configure 2 check 2'

    assert client.get()['status'] == 200, 'routes edit GET 2'
    assert client.post()['status'] == 200, 'routes edit POST 2'

    assert 'success' in client.conf_delete(
        'routes/0'
    ), 'routes edit configure 3'

    assert client.get()['status'] == 404, 'routes edit GET 3'
    assert client.post()['status'] == 200, 'routes edit POST 3'

    assert 'error' in client.conf_delete(
        'routes/1'
    ), 'routes edit configure invalid'
    assert 'error' in client.conf_delete(
        'routes/-1'
    ), 'routes edit configure invalid 2'
    assert 'error' in client.conf_delete(
        'routes/blah'
    ), 'routes edit configure invalid 3'

    assert client.get()['status'] == 404, 'routes edit GET 4'
    assert client.post()['status'] == 200, 'routes edit POST 4'

    assert 'success' in client.conf_delete(
        'routes/0'
    ), 'routes edit configure 5'

    assert client.get()['status'] == 404, 'routes edit GET 5'
    assert client.post()['status'] == 404, 'routes edit POST 5'

    assert 'success' in client.conf_post(
        {"match": {"method": "POST"}, "action": {"return": 200}},
        'routes',
    ), 'routes edit configure 6'

    assert client.get()['status'] == 404, 'routes edit GET 6'
    assert client.post()['status'] == 200, 'routes edit POST 6'

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes/main"}},
            "routes": {"main": [{"action": {"return": 200}}]},
            "applications": {},
        }
    ), 'route edit configure 7'

    assert 'error' in client.conf_delete(
        'routes/0'
    ), 'routes edit configure invalid 4'
    assert 'error' in client.conf_delete(
        'routes/main'
    ), 'routes edit configure invalid 5'

    assert client.get()['status'] == 200, 'routes edit GET 7'

    assert 'success' in client.conf_delete(
        'listeners/*:8080'
    ), 'route edit configure 8'
    assert 'success' in client.conf_delete(
        'routes/main'
    ), 'route edit configure 9'


def test_match_edit(skip_alert):
    skip_alert(r'failed to apply new conf')

    route_match({"method": ["GET", "POST"]})

    assert client.get()['status'] == 200, 'match edit GET'
    assert client.post()['status'] == 200, 'match edit POST'
    assert client.put()['status'] == 404, 'match edit PUT'

    assert 'success' in client.conf_post(
        '\"PUT\"', 'routes/0/match/method'
    ), 'match edit configure 2'
    assert ['GET', 'POST', 'PUT'] == client.conf_get(
        'routes/0/match/method'
    ), 'match edit configure 2 check'

    assert client.get()['status'] == 200, 'match edit GET 2'
    assert client.post()['status'] == 200, 'match edit POST 2'
    assert client.put()['status'] == 200, 'match edit PUT 2'

    assert 'success' in client.conf_delete(
        'routes/0/match/method/1'
    ), 'match edit configure 3'
    assert ['GET', 'PUT'] == client.conf_get(
        'routes/0/match/method'
    ), 'match edit configure 3 check'

    assert client.get()['status'] == 200, 'match edit GET 3'
    assert client.post()['status'] == 404, 'match edit POST 3'
    assert client.put()['status'] == 200, 'match edit PUT 3'

    assert 'success' in client.conf_delete(
        'routes/0/match/method/1'
    ), 'match edit configure 4'
    assert ['GET'] == client.conf_get(
        'routes/0/match/method'
    ), 'match edit configure 4 check'

    assert client.get()['status'] == 200, 'match edit GET 4'
    assert client.post()['status'] == 404, 'match edit POST 4'
    assert client.put()['status'] == 404, 'match edit PUT 4'

    assert 'error' in client.conf_delete(
        'routes/0/match/method/1'
    ), 'match edit configure invalid'
    assert 'error' in client.conf_delete(
        'routes/0/match/method/-1'
    ), 'match edit configure invalid 2'
    assert 'error' in client.conf_delete(
        'routes/0/match/method/blah'
    ), 'match edit configure invalid 3'
    assert ['GET'] == client.conf_get(
        'routes/0/match/method'
    ), 'match edit configure 5 check'

    assert client.get()['status'] == 200, 'match edit GET 5'
    assert client.post()['status'] == 404, 'match edit POST 5'
    assert client.put()['status'] == 404, 'match edit PUT 5'

    assert 'success' in client.conf_delete(
        'routes/0/match/method/0'
    ), 'match edit configure 6'
    assert [] == client.conf_get(
        'routes/0/match/method'
    ), 'match edit configure 6 check'

    assert client.get()['status'] == 200, 'match edit GET 6'
    assert client.post()['status'] == 200, 'match edit POST 6'
    assert client.put()['status'] == 200, 'match edit PUT 6'

    assert 'success' in client.conf(
        '"GET"', 'routes/0/match/method'
    ), 'match edit configure 7'

    assert client.get()['status'] == 200, 'match edit GET 7'
    assert client.post()['status'] == 404, 'match edit POST 7'
    assert client.put()['status'] == 404, 'match edit PUT 7'

    assert 'error' in client.conf_delete(
        'routes/0/match/method/0'
    ), 'match edit configure invalid 5'
    assert 'error' in client.conf(
        {}, 'routes/0/action'
    ), 'match edit configure invalid 6'

    assert 'success' in client.conf(
        {}, 'routes/0/match'
    ), 'match edit configure 8'

    assert client.get()['status'] == 200, 'match edit GET 8'


def test_routes_match_rules():
    route_match({"method": "GET", "host": "localhost", "uri": "/"})

    assert client.get()['status'] == 200, 'routes match rules'


def test_routes_loop():
    assert 'success' in route(
        {"match": {"uri": "/"}, "action": {"pass": "routes"}}
    ), 'routes loop configure'

    assert client.get()['status'] == 500, 'routes loop'


def test_routes_match_headers():
    route_match({"headers": {"host": "localhost"}})

    assert client.get()['status'] == 200, 'match headers'
    host('Localhost', 200)
    host('localhost.com', 404)
    host('llocalhost', 404)
    host('host', 404)


def test_routes_match_headers_multiple():
    route_match({"headers": {"host": "localhost", "x-blah": "test"}})

    assert client.get()['status'] == 404, 'match headers multiple'
    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": "test",
                "Connection": "close",
            }
        )['status']
        == 200
    ), 'match headers multiple 2'

    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": "",
                "Connection": "close",
            }
        )['status']
        == 404
    ), 'match headers multiple 3'


def test_routes_match_headers_multiple_values():
    route_match({"headers": {"x-blah": "test"}})

    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": ["test", "test", "test"],
                "Connection": "close",
            }
        )['status']
        == 200
    ), 'match headers multiple values'
    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": ["test", "blah", "test"],
                "Connection": "close",
            }
        )['status']
        == 404
    ), 'match headers multiple values 2'
    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": ["test", "", "test"],
                "Connection": "close",
            }
        )['status']
        == 404
    ), 'match headers multiple values 3'


def test_routes_match_headers_multiple_rules():
    route_match({"headers": {"x-blah": ["test", "blah"]}})

    assert client.get()['status'] == 404, 'match headers multiple rules'
    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": "test",
                "Connection": "close",
            }
        )['status']
        == 200
    ), 'match headers multiple rules 2'
    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": "blah",
                "Connection": "close",
            }
        )['status']
        == 200
    ), 'match headers multiple rules 3'
    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": ["test", "blah", "test"],
                "Connection": "close",
            }
        )['status']
        == 200
    ), 'match headers multiple rules 4'

    assert (
        client.get(
            headers={
                "Host": "localhost",
                "X-blah": ["blah", ""],
                "Connection": "close",
            }
        )['status']
        == 404
    ), 'match headers multiple rules 5'


def test_routes_match_headers_case_insensitive():
    route_match({"headers": {"X-BLAH": "TEST"}})

    assert (
        client.get(
            headers={
                "Host": "localhost",
                "x-blah": "test",
                "Connection": "close",
            }
        )['status']
        == 200
    ), 'match headers case insensitive'


def test_routes_match_headers_transfer_encoding():
    # The parser marks Transfer-Encoding "skip" so that it is not forwarded.
    # A route still sees it.
    assert 'success' in client.conf(
        {"http": {"chunked_transform": True}}, 'settings'
    )

    route_match({"headers": {"Transfer-Encoding": "chunked"}})

    assert client.get()['status'] == 404, 'no Transfer-Encoding'
    assert (
        client.post(
            headers={
                "Host": "localhost",
                "Transfer-Encoding": "chunked",
                "Connection": "close",
            },
            body='1\r\nx\r\n0\r\n\r\n',
        )['status']
        == 200
    ), 'match Transfer-Encoding'


def test_routes_match_headers_invalid():
    route_match_invalid({"headers": ["blah"]})
    route_match_invalid({"headers": {"foo": ["bar", {}]}})
    route_match_invalid({"headers": {"": "blah"}})


def test_routes_match_headers_empty_rule():
    route_match({"headers": {"x-blah": ""}})

    def blah(value, status):
        assert (
            client.get(
                headers={
                    'Host': 'localhost',
                    'X-Blah': value,
                    'Connection': 'close',
                }
            )['status']
            == status
        ), 'match headers empty rule'

    assert client.get()['status'] == 404, 'no field'
    blah('test', 404)
    blah('', 200)


def test_routes_match_headers_empty():
    route_match({"headers": {}})
    assert client.get()['status'] == 200, 'empty'

    route_match({"headers": []})
    assert client.get()['status'] == 200, 'empty 2'


def test_routes_match_headers_rule_array_empty():
    route_match({"headers": {"blah": []}})

    assert client.get()['status'] == 404, 'array empty'
    assert (
        client.get(
            headers={
                "Host": "localhost",
                "blah": "foo",
                "Connection": "close",
            }
        )['status']
        == 200
    ), 'match headers rule array empty 2'


def test_routes_match_headers_array():
    route_match(
        {
            "headers": [
                {"x-header1": "foo*"},
                {"x-header2": "bar"},
                {"x-header3": ["foo", "bar"]},
                {"x-header1": "bar", "x-header4": "foo"},
            ]
        }
    )

    def check_headers(hds):
        hds = dict({"Host": "localhost", "Connection": "close"}, **hds)
        assert client.get(headers=hds)['status'] == 200, 'headers array match'

    def check_headers_404(hds):
        hds = dict({"Host": "localhost", "Connection": "close"}, **hds)
        assert (
            client.get(headers=hds)['status'] == 404
        ), 'headers array no match'

    assert client.get()['status'] == 404, 'match headers array'
    check_headers({"x-header1": "foo123"})
    check_headers({"x-header2": "bar"})
    check_headers({"x-header3": "bar"})
    check_headers_404({"x-header1": "bar"})
    check_headers({"x-header1": "bar", "x-header4": "foo"})

    assert 'success' in client.conf_delete(
        'routes/0/match/headers/1'
    ), 'match headers array configure 2'

    check_headers_404({"x-header2": "bar"})
    check_headers({"x-header3": "foo"})


def test_routes_match_arguments():
    route_match({"arguments": {"foo": "bar"}})

    assert client.get()['status'] == 404, 'args'
    assert client.get(url='/?foo=bar')['status'] == 200, 'args 2'
    assert client.get(url='/?foo=bar1')['status'] == 404, 'args 3'
    assert client.get(url='/?1foo=bar')['status'] == 404, 'args 4'
    assert client.get(url='/?Foo=bar')['status'] == 404, 'case'
    assert client.get(url='/?foo=Bar')['status'] == 404, 'case 2'


def test_routes_match_arguments_chars():
    chars = (
        " !\"%23$%25%26'()*%2B,-./0123456789:;<%3D>?@"
        "ABCDEFGHIJKLMNOPQRSTUVWXYZ[\\]^_`abcdefghijklmnopqrstuvwxyz{|}~"
    )

    chars_enc = ""
    for h1 in ["2", "3", "4", "5", "6", "7"]:
        for h2 in [
            "0",
            "1",
            "2",
            "3",
            "4",
            "5",
            "6",
            "7",
            "8",
            "9",
            "A",
            "B",
            "C",
            "D",
            "E",
            "F",
        ]:
            chars_enc += f'%{h1}{h2}'
    chars_enc = chars_enc[:-3]

    def check_args(args, query):
        route_match({"arguments": args})
        query = query.replace(' ', '%20')
        assert client.get(url=f'/?{query}')['status'] == 200

    check_args({chars: chars}, f'{chars}={chars}')
    check_args({chars: chars}, f'{chars}={chars_enc}')
    check_args({chars: chars}, f'{chars_enc}={chars}')
    check_args({chars: chars}, f'{chars_enc}={chars_enc}')
    check_args({chars_enc: chars_enc}, f'{chars}={chars}')
    check_args({chars_enc: chars_enc}, f'{chars}={chars_enc}')
    check_args({chars_enc: chars_enc}, f'{chars_enc}={chars}')
    check_args({chars_enc: chars_enc}, f'{chars_enc}={chars_enc}')


def test_routes_match_arguments_empty():
    route_match({"arguments": {}})
    assert client.get()['status'] == 200, 'arguments empty'

    route_match({"arguments": []})
    assert client.get()['status'] == 200, 'arguments empty 2'


def test_routes_match_arguments_space():
    route_match({"arguments": {"+fo o%20": "%20b+a r"}})
    assert client.get(url='/? fo o = b a r&')['status'] == 400
    assert client.get(url='/?+fo+o+=+b+a+r&')['status'] == 200
    assert client.get(url='/?%20fo%20o%20=%20b%20a%20r&')['status'] == 200

    route_match({"arguments": {"%20foo": " bar"}})
    assert client.get(url='/? foo= bar')['status'] == 400
    assert client.get(url='/?+foo=+bar')['status'] == 200
    assert client.get(url='/?%20foo=%20bar')['status'] == 200
    assert client.get(url='/?+foo= bar')['status'] == 400
    assert client.get(url='/?%20foo=+bar')['status'] == 200


def test_routes_match_arguments_equal():
    route_match({"arguments": {"=": "="}})
    assert client.get(url='/?%3D=%3D')['status'] == 200
    assert client.get(url='/?%3D==')['status'] == 200
    assert client.get(url='/?===')['status'] == 404
    assert client.get(url='/?%3D%3D%3D')['status'] == 404
    assert client.get(url='/?==%3D')['status'] == 404


def test_routes_match_arguments_enc():
    route_match({"arguments": {"Ю": "н"}})
    assert client.get(url='/?%D0%AE=%D0%BD')['status'] == 200
    assert client.get(url='/?%d0%ae=%d0%Bd')['status'] == 200


def test_routes_match_arguments_hash():
    route_match({"arguments": {"#": "#"}})
    assert client.get(url='/?%23=%23')['status'] == 200
    assert client.get(url='/?%23=%23#')['status'] == 200
    assert client.get(url='/?#=#')['status'] == 404
    assert client.get(url='/?%23=#')['status'] == 404


def test_routes_match_arguments_wildcard():
    route_match({"arguments": {"foo": "*"}})
    assert client.get(url='/?foo')['status'] == 200
    assert client.get(url='/?foo=')['status'] == 200
    assert client.get(url='/?foo=blah')['status'] == 200
    assert client.get(url='/?blah=foo')['status'] == 404

    route_match({"arguments": {"foo": "%25*"}})
    assert client.get(url='/?foo=%xx')['status'] == 200

    route_match({"arguments": {"foo": "%2A*"}})
    assert client.get(url='/?foo=*xx')['status'] == 200
    assert client.get(url='/?foo=xx')['status'] == 404

    route_match({"arguments": {"foo": "*%2A"}})
    assert client.get(url='/?foo=xx*')['status'] == 200
    assert client.get(url='/?foo=xx*x')['status'] == 404

    route_match({"arguments": {"foo": "1*2"}})
    assert client.get(url='/?foo=12')['status'] == 200
    assert client.get(url='/?foo=1blah2')['status'] == 200
    assert client.get(url='/?foo=1%2A2')['status'] == 200
    assert client.get(url='/?foo=x12')['status'] == 404

    route_match({"arguments": {"foo": "bar*", "%25": "%25"}})
    assert client.get(url='/?foo=barxx&%=%')['status'] == 200
    assert client.get(url='/?foo=barxx&x%=%')['status'] == 404


def test_routes_match_arguments_negative():
    route_match({"arguments": {"foo": "!"}})
    assert client.get(url='/?bar')['status'] == 404
    assert client.get(url='/?foo')['status'] == 404
    assert client.get(url='/?foo=')['status'] == 404
    assert client.get(url='/?foo=%25')['status'] == 200

    route_match({"arguments": {"foo": "!*"}})
    assert client.get(url='/?bar')['status'] == 404
    assert client.get(url='/?foo')['status'] == 404
    assert client.get(url='/?foo=')['status'] == 404
    assert client.get(url='/?foo=blah')['status'] == 404

    route_match({"arguments": {"foo": "!%25"}})
    assert client.get(url='/?foo=blah')['status'] == 200
    assert client.get(url='/?foo=%')['status'] == 404

    route_match({"arguments": {"foo": "%21blah"}})
    assert client.get(url='/?foo=%21blah')['status'] == 200
    assert client.get(url='/?foo=!blah')['status'] == 200
    assert client.get(url='/?foo=bar')['status'] == 404

    route_match({"arguments": {"foo": "!!%21*a"}})
    assert client.get(url='/?foo=blah')['status'] == 200
    assert client.get(url='/?foo=!blah')['status'] == 200
    assert client.get(url='/?foo=!!a')['status'] == 404
    assert client.get(url='/?foo=!!bla')['status'] == 404


def test_routes_match_arguments_percent():
    route_match({"arguments": {"%25": "%25"}})
    assert client.get(url='/?%=%')['status'] == 200
    assert client.get(url='/?%25=%25')['status'] == 200
    assert client.get(url='/?%25=%')['status'] == 200

    route_match({"arguments": {"%251": "%252"}})
    assert client.get(url='/?%1=%2')['status'] == 200
    assert client.get(url='/?%251=%252')['status'] == 200
    assert client.get(url='/?%251=%2')['status'] == 200

    route_match({"arguments": {"%25%21%251": "%25%24%252"}})
    assert client.get(url='/?%!%1=%$%2')['status'] == 200
    assert client.get(url='/?%25!%251=%25$%252')['status'] == 200
    assert client.get(url='/?%25!%1=%$%2')['status'] == 200


def test_routes_match_arguments_ampersand():
    route_match({"arguments": {"foo": "&"}})
    assert client.get(url='/?foo=%26')['status'] == 200
    assert client.get(url='/?foo=%26&')['status'] == 200
    assert client.get(url='/?foo=%26%26')['status'] == 404
    assert client.get(url='/?foo=&')['status'] == 404

    route_match({"arguments": {"&": ""}})
    assert client.get(url='/?%26=')['status'] == 200
    assert client.get(url='/?%26=&')['status'] == 200
    assert client.get(url='/?%26=%26')['status'] == 404
    assert client.get(url='/?&=')['status'] == 404


def test_routes_match_arguments_complex():
    route_match({"arguments": {"foo": ""}})

    assert client.get(url='/?foo')['status'] == 200, 'complex'
    assert client.get(url='/?blah=blah&foo=')['status'] == 200, 'complex 2'
    assert client.get(url='/?&&&foo&&&')['status'] == 200, 'complex 3'
    assert client.get(url='/?foo&foo=bar&foo')['status'] == 404, 'complex 4'
    assert client.get(url='/?foo=&foo')['status'] == 200, 'complex 5'
    assert client.get(url='/?&=&foo&==&')['status'] == 200, 'complex 6'
    assert client.get(url='/?&=&bar&==&')['status'] == 404, 'complex 7'


def test_routes_match_arguments_multiple():
    route_match({"arguments": {"foo": "bar", "blah": "test"}})

    assert client.get()['status'] == 404, 'multiple'
    assert client.get(url='/?foo=bar&blah=test')['status'] == 200, 'multiple 2'
    assert client.get(url='/?foo=bar&blah')['status'] == 404, 'multiple 3'
    assert client.get(url='/?foo=bar&blah=tes')['status'] == 404, 'multiple 4'
    assert (
        client.get(url='/?foo=b%61r&bl%61h=t%65st')['status'] == 200
    ), 'multiple 5'


def test_routes_match_arguments_multiple_rules():
    route_match({"arguments": {"foo": ["bar", "blah"]}})

    assert client.get()['status'] == 404, 'rules'
    assert client.get(url='/?foo=bar')['status'] == 200, 'rules 2'
    assert client.get(url='/?foo=blah')['status'] == 200, 'rules 3'
    assert (
        client.get(url='/?foo=blah&foo=bar&foo=blah')['status'] == 200
    ), 'rules 4'
    assert client.get(url='/?foo=blah&foo=bar&foo=')['status'] == 404, 'rules 5'


def test_routes_match_arguments_array():
    route_match(
        {
            "arguments": [
                {"var1": "val1*"},
                {"var2": "val2"},
                {"var3": ["foo", "bar"]},
                {"var1": "bar", "var4": "foo"},
            ]
        }
    )

    assert client.get()['status'] == 404, 'arr'
    assert client.get(url='/?var1=val123')['status'] == 200, 'arr 2'
    assert client.get(url='/?var2=val2')['status'] == 200, 'arr 3'
    assert client.get(url='/?var3=bar')['status'] == 200, 'arr 4'
    assert client.get(url='/?var1=bar')['status'] == 404, 'arr 5'
    assert client.get(url='/?var1=bar&var4=foo')['status'] == 200, 'arr 6'

    assert 'success' in client.conf_delete(
        'routes/0/match/arguments/1'
    ), 'match arguments array configure 2'

    assert client.get(url='/?var2=val2')['status'] == 404, 'arr 7'
    assert client.get(url='/?var3=foo')['status'] == 200, 'arr 8'


def test_routes_match_arguments_invalid():
    route_match_invalid({"arguments": ["var"]})
    route_match_invalid({"arguments": [{"var1": {}}]})
    route_match_invalid({"arguments": {"": "bar"}})
    route_match_invalid({"arguments": {"foo": "%"}})
    route_match_invalid({"arguments": {"foo": "%1G"}})
    route_match_invalid({"arguments": {"%": "bar"}})
    route_match_invalid({"arguments": {"foo": "%0"}})
    route_match_invalid({"arguments": {"foo": "%%1F"}})
    route_match_invalid({"arguments": {"%%1F": ""}})
    route_match_invalid({"arguments": {"%7%F": ""}})


def test_routes_match_query():
    route_match({"query": "!"})
    assert client.get(url='/')['status'] == 404
    assert client.get(url='/?')['status'] == 404
    assert client.get(url='/?foo')['status'] == 200
    assert client.get(url='/?foo=')['status'] == 200
    assert client.get(url='/?foo=baz')['status'] == 200

    route_match({"query": "foo=%26"})
    assert client.get(url='/?foo=&')['status'] == 200

    route_match({"query": "a=b&c=d"})
    assert client.get(url='/?a=b&c=d')['status'] == 200

    route_match({"query": "a=b%26c%3Dd"})
    assert client.get(url='/?a=b%26c%3Dd')['status'] == 200
    assert client.get(url='/?a=b&c=d')['status'] == 200

    route_match({"query": "a=b%26c%3Dd+e"})
    assert client.get(url='/?a=b&c=d e')['status'] == 400
    assert client.get(url='/?a=b&c=d+e')['status'] == 200
    assert client.get(url='/?a=b&c=d%20e')['status'] == 200


def test_routes_match_query_array():
    route_match({"query": ["foo", "bar"]})

    assert client.get()['status'] == 404, 'no args'
    assert client.get(url='/?foo')['status'] == 200, 'arg first'
    assert client.get(url='/?bar')['status'] == 200, 'arg second'

    assert 'success' in client.conf_delete(
        'routes/0/match/query/1'
    ), 'query array remove second'

    assert client.get(url='/?foo')['status'] == 200, 'still arg first'
    assert client.get(url='/?bar')['status'] == 404, 'no arg second'

    route_match({"query": ["!f", "foo"]})

    assert client.get(url='/?f')['status'] == 404, 'negative arg'
    assert client.get(url='/?fo')['status'] == 404, 'negative arg 2'
    assert client.get(url='/?foo')['status'] == 200, 'negative arg 3'

    route_match({"query": []})
    assert client.get()['status'] == 200, 'empty array'


def test_routes_match_query_invalid():
    route_match_invalid({"query": [1]})
    route_match_invalid({"query": "%"})
    route_match_invalid({"query": "%1G"})
    route_match_invalid({"query": "%0"})
    route_match_invalid({"query": "%%1F"})
    route_match_invalid({"query": ["foo", "%3D", "%%1F"]})


def test_routes_match_cookies():
    route_match({"cookies": {"foO": "bar"}})

    assert client.get()['status'] == 404, 'cookie'
    cookie('foO=bar', 200)
    cookie('foO=bar;1', 200)
    cookie(['foO=bar', 'blah=blah'], 200)
    cookie('foO=bar; blah=blah', 200)
    cookie('Foo=bar', 404)
    cookie('foO=Bar', 404)
    cookie('foO=bar1', 404)
    cookie('1foO=bar;', 404)


def test_routes_match_cookies_empty():
    route_match({"cookies": {}})
    assert client.get()['status'] == 200, 'cookies empty'

    route_match({"cookies": []})
    assert client.get()['status'] == 200, 'cookies empty 2'


def test_routes_match_cookies_invalid():
    route_match_invalid({"cookies": ["var"]})
    route_match_invalid({"cookies": [{"foo": {}}]})


def test_routes_match_cookies_complex():
    route_match({"cookies": {"foo": "bar=baz"}})
    cookie('foo=bar=baz', 200)
    cookie('   foo=bar=baz   ', 200)
    cookie('=foo=bar=baz', 404)

    route_match({"cookies": {"foo": ""}})
    cookie('foo=', 200)
    cookie('foo=;', 200)
    cookie('  foo=;', 200)
    cookie('foo', 404)
    cookie('', 404)
    cookie('=', 404)


def test_routes_match_cookies_multiple():
    route_match({"cookies": {"foo": "bar", "blah": "blah"}})

    assert client.get()['status'] == 404, 'multiple'
    cookie('foo=bar; blah=blah', 200)
    cookie(['foo=bar', 'blah=blah'], 200)
    cookie(['foo=bar; blah', 'blah'], 404)
    cookie(['foo=bar; blah=test', 'blah=blah'], 404)


def test_routes_match_cookies_multiple_values():
    route_match({"cookies": {"blah": "blah"}})

    cookie(['blah=blah', 'blah=blah', 'blah=blah'], 200)
    cookie(['blah=blah', 'blah=test', 'blah=blah'], 404)
    cookie(['blah=blah; blah=', 'blah=blah'], 404)


def test_routes_match_cookies_multiple_rules():
    route_match({"cookies": {"blah": ["test", "blah"]}})

    assert client.get()['status'] == 404, 'multiple rules'
    cookie('blah=test', 200)
    cookie('blah=blah', 200)
    cookie(['blah=blah', 'blah=test', 'blah=blah'], 200)
    cookie(['blah=blah; blah=test', 'blah=blah'], 200)
    cookie(['blah=blah', 'blah'], 200)  # invalid cookie


def test_routes_match_cookies_array():
    route_match(
        {
            "cookies": [
                {"var1": "val1*"},
                {"var2": "val2"},
                {"var3": ["foo", "bar"]},
                {"var1": "bar", "var4": "foo"},
            ]
        }
    )

    assert client.get()['status'] == 404, 'cookies array'
    cookie('var1=val123', 200)
    cookie('var2=val2', 200)
    cookie(' var2=val2 ', 200)
    cookie('var3=bar', 200)
    cookie('var3=bar;', 200)
    cookie('var1=bar', 404)
    cookie('var1=bar; var4=foo;', 200)
    cookie(['var1=bar', 'var4=foo'], 200)

    assert 'success' in client.conf_delete(
        'routes/0/match/cookies/1'
    ), 'match cookies array configure 2'

    cookie('var2=val2', 404)
    cookie('var3=foo', 200)


def test_routes_match_scheme():
    route_match({"scheme": "http"})
    route_match({"scheme": "https"})
    route_match({"scheme": "HtTp"})
    route_match({"scheme": "HtTpS"})


def test_routes_match_scheme_invalid():
    route_match_invalid({"scheme": ["http"]})
    route_match_invalid({"scheme": "ftp"})
    route_match_invalid({"scheme": "ws"})
    route_match_invalid({"scheme": "*"})
    route_match_invalid({"scheme": ""})


def test_routes_source_port():
    def sock_port():
        sock = client.http(b'', raw=True, no_recv=True)
        port = sock.getsockname()[1]
        return (sock, port)

    sock, port = sock_port()
    sock2, _ = sock_port()

    route_match({"source": f'127.0.0.1:{port}'})
    assert client.get(sock=sock)['status'] == 200, 'exact'
    assert client.get(sock=sock2)['status'] == 404, 'exact 2'

    sock, port = sock_port()
    sock2, _ = sock_port()

    route_match({"source": f'!127.0.0.1:{port}'})
    assert client.get(sock=sock)['status'] == 404, 'negative'
    assert client.get(sock=sock2)['status'] == 200, 'negative 2'

    sock, port = sock_port()
    sock2, _ = sock_port()

    route_match({"source": [f'*:{port}', "!127.0.0.1"]})
    assert client.get(sock=sock)['status'] == 404, 'negative 3'
    assert client.get(sock=sock2)['status'] == 404, 'negative 4'

    sock, port = sock_port()
    sock2, _ = sock_port()

    route_match({"source": f'127.0.0.1:{port}-{port}'})
    assert client.get(sock=sock)['status'] == 200, 'range single'
    assert client.get(sock=sock2)['status'] == 404, 'range single 2'

    socks = [
        sock_port(),
        sock_port(),
        sock_port(),
        sock_port(),
        sock_port(),
    ]
    socks.sort(key=lambda sock: sock[1])

    route_match({"source": f'127.0.0.1:{socks[1][1]}-{socks[3][1]}'})
    assert client.get(sock=socks[0][0])['status'] == 404, 'range'
    assert client.get(sock=socks[1][0])['status'] == 200, 'range 2'
    assert client.get(sock=socks[2][0])['status'] == 200, 'range 3'
    assert client.get(sock=socks[3][0])['status'] == 200, 'range 4'
    assert client.get(sock=socks[4][0])['status'] == 404, 'range 5'

    socks = [
        sock_port(),
        sock_port(),
        sock_port(),
    ]
    socks.sort(key=lambda sock: sock[1])

    route_match(
        {
            "source": [
                f'127.0.0.1:{socks[0][1]}',
                f'127.0.0.1:{socks[2][1]}',
            ]
        }
    )
    assert client.get(sock=socks[0][0])['status'] == 200, 'array'
    assert client.get(sock=socks[1][0])['status'] == 404, 'array 2'
    assert client.get(sock=socks[2][0])['status'] == 200, 'array 3'


def test_routes_source_addr():
    assert 'success' in client.conf(
        {
            "*:8080": {"pass": "routes"},
            "[::1]:8081": {"pass": "routes"},
        },
        'listeners',
    ), 'source listeners configure'

    def get_ipv6():
        return client.get(sock_type='ipv6', port=8081)

    route_match({"source": "127.0.0.1"})
    assert client.get()['status'] == 200, 'exact'
    assert get_ipv6()['status'] == 404, 'exact ipv6'

    route_match({"source": ["127.0.0.1"]})
    assert client.get()['status'] == 200, 'exact 2'
    assert get_ipv6()['status'] == 404, 'exact 2 ipv6'

    route_match({"source": "!127.0.0.1"})
    assert client.get()['status'] == 404, 'exact neg'
    assert get_ipv6()['status'] == 200, 'exact neg ipv6'

    route_match({"source": "127.0.0.2"})
    assert client.get()['status'] == 404, 'exact 3'
    assert get_ipv6()['status'] == 404, 'exact 3 ipv6'

    route_match({"source": "127.0.0.1-127.0.0.1"})
    assert client.get()['status'] == 200, 'range single'
    assert get_ipv6()['status'] == 404, 'range single ipv6'

    route_match({"source": "127.0.0.2-127.0.0.2"})
    assert client.get()['status'] == 404, 'range single 2'
    assert get_ipv6()['status'] == 404, 'range single 2 ipv6'

    route_match({"source": "127.0.0.2-127.0.0.3"})
    assert client.get()['status'] == 404, 'range'
    assert get_ipv6()['status'] == 404, 'range ipv6'

    route_match({"source": "127.0.0.1-127.0.0.2"})
    assert client.get()['status'] == 200, 'range 2'
    assert get_ipv6()['status'] == 404, 'range 2 ipv6'

    route_match({"source": "127.0.0.0-127.0.0.2"})
    assert client.get()['status'] == 200, 'range 3'
    assert get_ipv6()['status'] == 404, 'range 3 ipv6'

    route_match({"source": "127.0.0.0-127.0.0.1"})
    assert client.get()['status'] == 200, 'range 4'
    assert get_ipv6()['status'] == 404, 'range 4 ipv6'

    route_match({"source": "126.0.0.0-127.0.0.0"})
    assert client.get()['status'] == 404, 'range 5'
    assert get_ipv6()['status'] == 404, 'range 5 ipv6'

    route_match({"source": "126.126.126.126-127.0.0.2"})
    assert client.get()['status'] == 200, 'range 6'
    assert get_ipv6()['status'] == 404, 'range 6 ipv6'


def test_routes_source_ipv6():
    assert 'success' in client.conf(
        {
            "[::1]:8080": {"pass": "routes"},
            "127.0.0.1:8081": {"pass": "routes"},
        },
        'listeners',
    ), 'source listeners configure'

    route_match({"source": "::1"})
    assert client.get(sock_type='ipv6')['status'] == 200, 'exact'
    assert client.get(port=8081)['status'] == 404, 'exact ipv4'

    route_match({"source": ["::1"]})
    assert client.get(sock_type='ipv6')['status'] == 200, 'exact 2'
    assert client.get(port=8081)['status'] == 404, 'exact 2 ipv4'

    route_match({"source": "!::1"})
    assert client.get(sock_type='ipv6')['status'] == 404, 'exact neg'
    assert client.get(port=8081)['status'] == 200, 'exact neg ipv4'

    route_match({"source": "::2"})
    assert client.get(sock_type='ipv6')['status'] == 404, 'exact 3'
    assert client.get(port=8081)['status'] == 404, 'exact 3 ipv4'

    route_match({"source": "::1-::1"})
    assert client.get(sock_type='ipv6')['status'] == 200, 'range'
    assert client.get(port=8081)['status'] == 404, 'range ipv4'

    route_match({"source": "::2-::2"})
    assert client.get(sock_type='ipv6')['status'] == 404, 'range 2'
    assert client.get(port=8081)['status'] == 404, 'range 2 ipv4'

    route_match({"source": "::2-::3"})
    assert client.get(sock_type='ipv6')['status'] == 404, 'range 3'
    assert client.get(port=8081)['status'] == 404, 'range 3 ipv4'

    route_match({"source": "::1-::2"})
    assert client.get(sock_type='ipv6')['status'] == 200, 'range 4'
    assert client.get(port=8081)['status'] == 404, 'range 4 ipv4'

    route_match({"source": "::0-::2"})
    assert client.get(sock_type='ipv6')['status'] == 200, 'range 5'
    assert client.get(port=8081)['status'] == 404, 'range 5 ipv4'

    route_match({"source": "::0-::1"})
    assert client.get(sock_type='ipv6')['status'] == 200, 'range 6'
    assert client.get(port=8081)['status'] == 404, 'range 6 ipv4'


def test_routes_source_cidr():
    assert 'success' in client.conf(
        {
            "*:8080": {"pass": "routes"},
            "[::1]:8081": {"pass": "routes"},
        },
        'listeners',
    ), 'source listeners configure'

    def get_ipv6():
        return client.get(sock_type='ipv6', port=8081)

    route_match({"source": "127.0.0.1/32"})
    assert client.get()['status'] == 200, '32'
    assert get_ipv6()['status'] == 404, '32 ipv6'

    route_match({"source": "127.0.0.0/32"})
    assert client.get()['status'] == 404, '32 2'
    assert get_ipv6()['status'] == 404, '32 2 ipv6'

    route_match({"source": "127.0.0.0/31"})
    assert client.get()['status'] == 200, '31'
    assert get_ipv6()['status'] == 404, '31 ipv6'

    route_match({"source": "0.0.0.0/1"})
    assert client.get()['status'] == 200, '1'
    assert get_ipv6()['status'] == 404, '1 ipv6'

    route_match({"source": "0.0.0.0/0"})
    assert client.get()['status'] == 200, '0'
    assert get_ipv6()['status'] == 404, '0 ipv6'


def test_routes_source_cidr_zero_prefix(findall):
    # With the prefix 0 no bit of the address is compared, so the short
    # forms name any IPv4 address, as they did before 1.37.4.
    for pattern in ('0/0', '0.0/0', '0.0.0/0'):
        route_match({"source": pattern})
        assert client.get()['status'] == 200, pattern

    route_match({"source": "!0/0"})
    assert client.get()['status'] == 404, 'negative'

    route_match({"destination": "0/0"})
    assert client.get()['status'] == 200, 'destination'

    # The patterns are valid, so there is no warning about them.
    assert not findall(r'which is not a valid IPv4 address'), 'no warning'


def test_routes_source_cidr_ipv6():
    assert 'success' in client.conf(
        {
            "[::1]:8080": {"pass": "routes"},
            "127.0.0.1:8081": {"pass": "routes"},
        },
        'listeners',
    ), 'source listeners configure'

    route_match({"source": "::1/128"})
    assert client.get(sock_type='ipv6')['status'] == 200, '128'
    assert client.get(port=8081)['status'] == 404, '128 ipv4'

    route_match({"source": "::0/128"})
    assert client.get(sock_type='ipv6')['status'] == 404, '128 2'
    assert client.get(port=8081)['status'] == 404, '128 ipv4'

    route_match({"source": "::0/127"})
    assert client.get(sock_type='ipv6')['status'] == 200, '127'
    assert client.get(port=8081)['status'] == 404, '127 ipv4'

    route_match({"source": "::0/32"})
    assert client.get(sock_type='ipv6')['status'] == 200, '32'
    assert client.get(port=8081)['status'] == 404, '32 ipv4'

    route_match({"source": "::0/1"})
    assert client.get(sock_type='ipv6')['status'] == 200, '1'
    assert client.get(port=8081)['status'] == 404, '1 ipv4'

    route_match({"source": "::/0"})
    assert client.get(sock_type='ipv6')['status'] == 200, '0'
    assert client.get(port=8081)['status'] == 404, '0 ipv4'


def test_routes_source_unix(temp_dir):
    addr = f'{temp_dir}/sock'

    assert 'success' in client.conf(
        {
            "127.0.0.1:8081": {"pass": "routes"},
            f'unix:{addr}': {"pass": "routes"},
        },
        'listeners',
    ), 'source listeners configure'

    route_match({"source": "!0.0.0.0/0"})
    assert (
        client.get(sock_type='unix', addr=addr)['status'] == 200
    ), 'unix ipv4 neg'

    route_match({"source": "!::/0"})
    assert (
        client.get(sock_type='unix', addr=addr)['status'] == 200
    ), 'unix ipv6 neg'

    route_match({"source": "unix"})
    assert client.get(port=8081)['status'] == 404, 'unix ipv4'
    assert client.get(sock_type='unix', addr=addr)['status'] == 200, 'unix'


def test_routes_match_source():
    route_match({"source": "::"})
    route_match(
        {
            "source": [
                "127.0.0.1",
                "192.168.0.10:8080",
                "192.168.0.11:8080-8090",
            ]
        }
    )
    route_match(
        {
            "source": [
                "10.0.0.0/8",
                "10.0.0.0/7:1000",
                "10.0.0.0/32:8080-8090",
            ]
        }
    )
    route_match(
        {
            "source": [
                "10.0.0.0-10.0.0.1",
                "10.0.0.0-11.0.0.0:1000",
                "127.0.0.0-127.0.0.255:8080-8090",
            ]
        }
    )
    route_match({"source": ["2001::", "[2002::]:8000", "[2003::]:8080-8090"]})
    route_match({"source": ["1:2:3:4:5:6:7::", "1:2:3:4:5:6:7::/112"]})

    # Not valid, but a stored configuration can have it.
    route_match({"source": ["fe80::1:", "[fe80::1:]:8080"]})

    route_match(
        {
            "source": [
                "2001::-200f:ffff:ffff:ffff:ffff:ffff:ffff:ffff",
                "[fe08::-feff::]:8000",
                "[fff0::-fff0::10]:8080-8090",
            ]
        }
    )
    route_match(
        {
            "source": [
                "2001::/16",
                "[0ff::/64]:8000",
                "[fff0:abcd:ffff:ffff:ffff::/128]:8080-8090",
            ]
        }
    )
    route_match({"source": "*:0-65535"})
    assert client.get()['status'] == 200, 'source any'


def test_routes_match_source_invalid():
    route_match_invalid({"source": "127"})
    route_match_invalid({"source": "256.0.0.1"})
    route_match_invalid({"source": "127.0.0."})
    route_match_invalid({"source": " 127.0.0.1"})
    route_match_invalid({"source": "127.0.0.1:"})
    route_match_invalid({"source": "127.0.0.1/"})
    route_match_invalid({"source": "11.0.0.0/33"})
    route_match_invalid({"source": "11.0.0.0/65536"})
    route_match_invalid({"source": "11.0.0.0-10.0.0.0"})
    route_match_invalid({"source": "11.0.0.0:3000-2000"})
    route_match_invalid({"source": ["11.0.0.0:3000-2000"]})
    route_match_invalid({"source": "[2001::]:3000-2000"})
    route_match_invalid({"source": "2001::-2000::"})
    route_match_invalid({"source": "2001::/129"})
    route_match_invalid({"source": "::FFFFF"})
    route_match_invalid({"source": "[::1]:"})
    route_match_invalid({"source": "[:::]:8080"})
    route_match_invalid({"source": "*:"})
    route_match_invalid({"source": "*:1-a"})
    route_match_invalid({"source": "*:65536"})


def test_routes_match_source_port_range_invalid():
    # A dash at either end of a port range leaves an empty half that
    # nxt_int_parse() must reject.  The pre-hardening parser silently
    # accepted a trailing dash ("8-" was read as the single port 8),
    # so these malformed ranges are explicit regression guards.
    route_match_invalid({"source": "127.0.0.1:8-"})
    route_match_invalid({"source": "127.0.0.1:-8"})
    route_match_invalid({"source": "127.0.0.1:-"})
    route_match_invalid({"source": "*:8-"})
    route_match_invalid({"source": "*:-8"})
    route_match_invalid({"source": "*:-"})
    route_match_invalid({"source": "[::1]:8-"})
    route_match_invalid({"source": "[::1]:-8"})


def test_routes_match_source_none():
    route_match({"source": []})
    assert client.get()['status'] == 404, 'source none'


def test_routes_match_destination():
    assert 'success' in client.conf(
        {"*:8080": {"pass": "routes"}, "*:8081": {"pass": "routes"}},
        'listeners',
    ), 'listeners configure'

    route_match({"destination": "*:8080"})
    assert client.get()['status'] == 200, 'dest'
    assert client.get(port=8081)['status'] == 404, 'dest 2'

    route_match({"destination": ["127.0.0.1:8080"]})
    assert client.get()['status'] == 200, 'dest 3'
    assert client.get(port=8081)['status'] == 404, 'dest 4'

    route_match({"destination": "!*:8080"})
    assert client.get()['status'] == 404, 'dest neg'
    assert client.get(port=8081)['status'] == 200, 'dest neg 2'

    route_match({"destination": ['!*:8080', '!*:8081']})
    assert client.get()['status'] == 404, 'dest neg 3'
    assert client.get(port=8081)['status'] == 404, 'dest neg 4'

    route_match({"destination": ['!*:8081', '!*:8082']})
    assert client.get()['status'] == 200, 'dest neg 5'

    route_match({"destination": ['*:8080', '!*:8080']})
    assert client.get()['status'] == 404, 'dest neg 6'

    route_match({"destination": ['127.0.0.1:8080', '*:8081', '!*:8080']})
    assert client.get()['status'] == 404, 'dest neg 7'
    assert client.get(port=8081)['status'] == 200, 'dest neg 8'

    route_match({"destination": ['!*:8081', '!*:8082', '*:8083']})
    assert client.get()['status'] == 404, 'dest neg 9'

    route_match({"destination": ['*:8081', '!127.0.0.1:8080', '*:8080']})
    assert client.get()['status'] == 404, 'dest neg 10'
    assert client.get(port=8081)['status'] == 200, 'dest neg 11'

    assert 'success' in client.conf_delete(
        'routes/0/match/destination/0'
    ), 'remove destination rule'
    assert client.get()['status'] == 404, 'dest neg 12'
    assert client.get(port=8081)['status'] == 404, 'dest neg 13'

    assert 'success' in client.conf_delete(
        'routes/0/match/destination/0'
    ), 'remove destination rule 2'
    assert client.get()['status'] == 200, 'dest neg 14'
    assert client.get(port=8081)['status'] == 404, 'dest neg 15'

    assert 'success' in client.conf_post(
        "\"!127.0.0.1\"", 'routes/0/match/destination'
    ), 'add destination rule'
    assert client.get()['status'] == 404, 'dest neg 16'
    assert client.get(port=8081)['status'] == 404, 'dest neg 17'


def test_routes_match_destination_proxy():
    assert 'success' in client.conf(
        {
            "listeners": {
                "*:8080": {"pass": "routes/first"},
                "*:8081": {"pass": "routes/second"},
            },
            "routes": {
                "first": [{"action": {"proxy": "http://127.0.0.1:8081"}}],
                "second": [
                    {
                        "match": {"destination": ["127.0.0.1:8081"]},
                        "action": {"return": 200},
                    }
                ],
            },
            "applications": {},
        }
    ), 'proxy configure'

    assert client.get()['status'] == 200, 'proxy'


def set_if(condition):
    assert 'success' in client.conf(f'"{condition}"', 'routes/0/match/if')


def test_routes_match_if():

    def try_if(condition, status):
        set_if(condition)
        assert client.get(url=f'/{condition}')['status'] == status

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "match": {"method": "GET"},
                    "action": {"return": 200},
                }
            ],
            "applications": {},
        }
    ), 'routing configure'

    # const

    try_if('', 404)
    try_if('0', 404)
    try_if('false', 404)
    try_if('undefined', 404)
    try_if('!', 200)
    try_if('!null', 200)
    try_if('1', 200)

    # variable

    set_if('$arg_foo')
    assert client.get(url='/bar?bar')['status'] == 404
    assert client.get(url='/foo_empty?foo')['status'] == 404
    assert client.get(url='/foo?foo=1')['status'] == 200

    set_if('!$arg_foo')
    assert client.get(url='/bar?bar')['status'] == 200
    assert client.get(url='/foo_empty?foo')['status'] == 200
    assert client.get(url='/foo?foo=1')['status'] == 404

def test_routes_match_if_njs(require):
    require({'modules': {'njs': 'any'}})

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "match": {"method": "GET"},
                    "action": {"return": 200},
                }
            ],
            "applications": {},
        }
    )

    set_if('`${args.foo == \'1\'}`')
    assert client.get(url='/foo_1?foo=1')['status'] == 200
    assert client.get(url='/foo_2?foo=2')['status'] == 404

    set_if('!`${args.foo == \'1\'}`')
    assert client.get(url='/foo_1?foo=1')['status'] == 404
    assert client.get(url='/foo_2?foo=2')['status'] == 200

    assert 'error' in client.conf('$arg_', 'routes/0/match/if')


def test_route_return_101_websocket_handshake():
    """A configured 101 is a plain response, not a protocol switch."""
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"return": 101}}],
            "applications": {},
        }
    ), 'route return 101'

    # A valid WebSocket handshake with one masked text frame pipelined in the
    # same write.  The frame must not start a frame reader on a 101 the router
    # built itself; before this it ran a NULL request state and crashed the
    # router.
    request = (
        'GET / HTTP/1.1\r\n'
        'Host: localhost\r\n'
        'Upgrade: websocket\r\n'
        'Connection: Upgrade\r\n'
        'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n'
        'Sec-WebSocket-Version: 13\r\n'
        '\r\n'
    ).encode()

    mask = b'\x01\x02\x03\x04'
    frame = b'\x81\x85' + mask + bytes(
        b ^ mask[i % 4] for i, b in enumerate(b'hello')
    )

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.settimeout(5)

    raw = b''

    try:
        sock.connect(('127.0.0.1', port_map.port(8080)))
        sock.sendall(request + frame)

        while not raw.endswith(b'\r\n\r\n'):
            part = sock.recv(1)

            if not part:
                break

            raw += part

    except OSError:
        pass

    finally:
        sock.close()

    assert raw.startswith(b'HTTP/1.1 101'), f'no plain 101: {raw[:200]!r}'
    assert b'Upgrade: websocket' not in raw, (
        f'101 treated as an upgrade: {raw[:400]!r}'
    )

    # The fixture fails the test if the router process was restarted.
    assert client.get()['status'] == 101, 'router lost after the frame'


def test_routes_match_regex_no_subject(require):
    # Without "?" or Host the subject is NULL, which PCRE1, and PCRE2 before
    # 10.40, refuse.
    require({'modules': {'regex': True}})

    def check(match, status, **kwargs):
        route_match(match)
        assert client.get(**kwargs)['status'] == status, match

    check({"query": "~^$"}, 200)
    check({"query": "~foo"}, 404)
    check({"query": "!~foo"}, 200)

    no_host = {'http_10': True, 'headers': {'Connection': 'close'}}

    check({"host": "~^$"}, 200, **no_host)
    check({"host": "!~foo"}, 200, **no_host)
