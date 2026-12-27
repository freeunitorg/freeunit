from pathlib import Path

import pytest

from unit.applications.proto import ApplicationProto

client = ApplicationProto()


@pytest.fixture(autouse=True)
def setup_method_fixture():
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "match": {"uri": "/"},
                    "action": {"rewrite": "/new", "pass": "routes"},
                },
                {"match": {"uri": "/new"}, "action": {"return": 200}},
            ],
            "applications": {},
            "settings": {"http": {"log_route": True}},
        },
    ), 'set initial configuration'


def set_rewrite(rewrite, uri):
    assert 'success' in client.conf(
        [
            {
                "match": {"uri": "/"},
                "action": {"rewrite": rewrite, "pass": "routes"},
            },
            {"match": {"uri": uri}, "action": {"return": 200}},
        ],
        'routes',
    )


def test_rewrite(findall, wait_for_record):
    assert client.get()['status'] == 200
    assert wait_for_record(r'\[notice\].*"routes/1" selected') is not None
    assert len(findall(r'\[notice\].*URI rewritten to "/new"')) == 1
    assert len(findall(r'\[notice\].*URI rewritten')) == 1

    set_rewrite("", "")
    assert client.get()['status'] == 500, 'empty result'


def test_rewrite_variable():
    set_rewrite("/$host", "/localhost")
    assert client.get()['status'] == 200

    set_rewrite("${uri}a", "/a")
    assert client.get()['status'] == 200


def test_rewrite_encoded():
    assert 'success' in client.conf(
        [
            {
                "match": {"uri": "/f"},
                "action": {"rewrite": "${request_uri}oo", "pass": "routes"},
            },
            {"match": {"uri": "/foo"}, "action": {"return": 200}},
        ],
        'routes',
    )
    assert client.get(url='/%66')['status'] == 200

    assert 'success' in client.conf(
        [
            {
                "match": {"uri": "/f"},
                "action": {
                    "rewrite": "${request_uri}o%6F",
                    "pass": "routes",
                },
            },
            {"match": {"uri": "/foo"}, "action": {"return": 200}},
        ],
        'routes',
    )
    assert client.get(url='/%66')['status'] == 200


def test_rewrite_arguments():
    assert 'success' in client.conf(
        [
            {
                "match": {"uri": "/foo", "arguments": {"arg": "val"}},
                "action": {"rewrite": "/new?some", "pass": "routes"},
            },
            {
                "match": {"uri": "/new", "arguments": {"arg": "val"}},
                "action": {"return": 200},
            },
        ],
        'routes',
    )
    assert client.get(url='/foo?arg=val')['status'] == 200


def test_rewrite_njs(require):
    require({'modules': {'njs': 'any'}})

    set_rewrite("`/${host}`", "/localhost")
    assert client.get()['status'] == 200


def test_rewrite_pass_variable():
    """A "pass" with variables applies the "rewrite" of its action once."""

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes/main"}},
            "routes": {
                "main": [
                    {"action": {"rewrite": "$uri/x", "pass": "routes/$host"}}
                ],
                "next": [
                    {
                        "match": {"uri": "/y/*"},
                        "action": {"return": 200},
                    },
                    {
                        "action": {
                            "rewrite": "/y$uri",
                            "pass": "routes/$host",
                        }
                    },
                ],
                "last": [
                    {"action": {"return": 301, "location": "$uri"}},
                ],
            },
        }
    )

    def location(uri, host):
        return client.get(
            url=uri, headers={'Host': host, 'Connection': 'close'}
        )

    assert location('/a', 'last')['headers']['Location'] == '/a/x'

    # The rewrite of the action that the resolved routes select still runs.
    assert location('/a', 'next')['status'] == 200


def set_rewrite_any(rewrite):
    assert 'success' in client.conf(
        [
            {
                "match": {"uri": "/"},
                "action": {"rewrite": rewrite, "pass": "routes"},
            },
            {"action": {"return": 200}},
        ],
        'routes',
    )


def test_rewrite_no_leading_slash(findall, wait_for_record):
    set_rewrite_any("$arg_path")

    assert client.get(url='/?path=/new')['status'] == 200
    assert len(findall(r'URI rewritten to "/new"')) == 1

    for path in ['new', 'new/', '.', '..', '../new', '?a']:
        assert client.get(url=f'/?path={path}')['status'] == 500, path

    assert client.get(url='/?path=')['status'] == 500, 'empty value'
    assert client.get()['status'] == 500, 'no argument'

    assert len(findall(r'URI rewritten')) == 1, 'no other rewrite'
    assert (
        wait_for_record(
            r'\[error\].*"rewrite" result "new" does not start with "/"'
        )
        is not None
    )


def test_rewrite_no_leading_slash_constant():
    for rewrite in ['new', 'new/', '..']:
        set_rewrite_any(rewrite)
        assert client.get()['status'] == 500, rewrite

    # The literal text is an encoded URI, so "%2F" is a "/".
    set_rewrite_any("%2Fnew")
    assert client.get()['status'] == 200


def test_rewrite_no_leading_slash_njs(require):
    require({'modules': {'njs': 'any'}})

    set_rewrite_any("`${args.path}`")

    assert client.get(url='/?path=/new')['status'] == 200
    assert client.get(url='/?path=new')['status'] == 500
    assert client.get()['status'] == 500, 'no argument'


def test_rewrite_location():
    def check_location(rewrite, expect):
        assert 'success' in client.conf(
            {
                "listeners": {"*:8080": {"pass": "routes"}},
                "routes": [
                    {
                        "action": {
                            "return": 301,
                            "location": "$uri",
                            "rewrite": rewrite,
                        }
                    }
                ],
            }
        )
        assert client.get()['headers']['Location'] == expect

    check_location('/new', '/new')
    check_location('${request_uri}new', '/new')


def test_rewrite_share(temp_dir):
    Path(f'{temp_dir}/dir').mkdir()
    Path(f'{temp_dir}/foo/').mkdir()
    Path(f'{temp_dir}/foo/index.html').write_text('fooindex', encoding='utf-8')

    # same action block

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "action": {
                        "rewrite": "${request_uri}dir",
                        "share": f'{temp_dir}$uri',
                    }
                }
            ],
        }
    )

    resp = client.get()
    assert resp['status'] == 301, 'redirect status'
    assert resp['headers']['Location'] == '/dir/', 'redirect Location'

    # request_uri

    index_path = f'{temp_dir}${{request_uri}}/index.html'
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "match": {"uri": "/foo"},
                    "action": {
                        "rewrite": "${request_uri}dir",
                        "pass": "routes",
                    },
                },
                {"action": {"share": index_path}},
            ],
        }
    )

    assert client.get(url='/foo')['body'] == 'fooindex'

    # different action block

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "match": {"uri": "/foo"},
                    "action": {
                        "rewrite": "${request_uri}dir",
                        "pass": "routes",
                    },
                },
                {
                    "action": {
                        "share": f'{temp_dir}/dir',
                    }
                },
            ],
        }
    )
    resp = client.get(url='/foo')
    assert resp['status'] == 301, 'redirect status 2'
    assert resp['headers']['Location'] == '/foodir/', 'redirect Location 2'


def test_rewrite_invalid(skip_alert):
    skip_alert(r'failed to apply new conf')

    def check_rewrite(rewrite):
        assert 'error' in client.conf(
            [
                {
                    "match": {"uri": "/"},
                    "action": {"rewrite": rewrite, "pass": "routes"},
                },
                {"action": {"return": 200}},
            ],
            'routes',
        )

    check_rewrite("/$blah")
    check_rewrite(["/"])
