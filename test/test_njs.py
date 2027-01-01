from pathlib import Path

import pytest

from unit.applications.proto import ApplicationProto
from unit.option import option
from unit.utils import waitforfiles

prerequisites = {'modules': {'njs': 'any'}}

client = ApplicationProto()


@pytest.fixture(autouse=True)
def setup_method_fixture(temp_dir):
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [{"action": {"share": f"{temp_dir}/assets$uri"}}],
        }
    )


def create_files(*files):
    assets_dir = f'{option.temp_dir}/assets/'
    Path(assets_dir).mkdir(exist_ok=True)

    _ = [Path(assets_dir + f).touch() for f in files]
    waitforfiles(*[assets_dir + f for f in files])


def set_share(share):
    assert 'success' in client.conf(share, 'routes/0/action/share')


def check_expression(expression, url='/'):
    set_share(f'"`{option.temp_dir}/assets{expression}`"')
    assert client.get(url=url)['status'] == 200


def test_njs_template_string(temp_dir):
    create_files('str', '`string`', '`backtick', 'l1\nl2')

    check_expression('/str')
    check_expression('/\\\\`backtick')
    check_expression('/l1\\nl2')

    set_share(f'"{temp_dir}/assets/`string`"')
    assert client.get()['status'] == 200


def test_njs_template_expression():
    create_files('str', 'localhost')

    check_expression('${uri}', '/str')
    check_expression('${uri}${host}')
    check_expression('${uri + host}')
    check_expression('${uri + `${host}`}')


def test_njs_iteration():
    create_files('Connection,Host', 'close,localhost')

    check_expression('/${Object.keys(headers).sort().join()}')
    check_expression('/${Object.values(headers).sort().join()}')


def test_njs_template_operator(search_in_file, wait_for_record, temp_dir):
    """The whole result of an expression is used, whichever operand it is."""
    create_files('str.txt')

    path = f'`{temp_dir}/assets/${{args.f}}`'

    set_share(f'"`${{args.f || ``}}` ? {path} : ``"')
    resp = client.get(url='/?f=str.txt')
    assert resp['status'] == 200
    assert resp['headers']['Content-Type'] == 'text/plain'

    # An empty operand gives an empty path.
    set_share(f'"`${{args.f || ``}}` && {path}"')
    assert client.get(url='/?f=str.txt')['status'] == 200
    assert client.get()['status'] == 404
    assert search_in_file('embedded zero byte') is None

    # The same for the newline that ends a record of the access log.
    assert 'success' in client.conf(
        {
            'path': f'{temp_dir}/access.log',
            'format': '`${args.f || ``}` ? `with ${args.f}` : `none`',
        },
        'access_log',
    )

    client.get(url='/?f=1')
    client.get(url='/?f=2')
    assert wait_for_record(r'^with 1$', 'access.log') is not None
    assert wait_for_record(r'^with 2$', 'access.log') is not None


def test_njs_variables(temp_dir):
    create_files('str', 'localhost', '127.0.0.1')

    check_expression('/${host}')
    check_expression('/${remoteAddr}')
    check_expression('/${headers.Host}')

    set_share(f'"`{temp_dir}/assets/${{cookies.foo}}`"')
    assert (
        client.get(headers={'Cookie': 'foo=str', 'Connection': 'close'})[
            'status'
        ]
        == 200
    ), 'cookies'

    set_share(f'"`{temp_dir}/assets/${{args.foo}}`"')
    assert client.get(url='/?foo=str')['status'] == 200, 'args'

    check_expression('/${vars.header_host}')

    set_share(f'"`{temp_dir}/assets/${{vars[\\"arg_foo\\"]}}`"')
    assert client.get(url='/?foo=str')['status'] == 200, 'vars'

    set_share(f'"`{temp_dir}/assets/${{vars.non_exist}}`"')
    assert client.get()['status'] == 404, 'undefined'

    create_files('undefined')
    assert client.get()['status'] == 200, 'undefined 2'


def test_njs_variables_cacheable(temp_dir):
    create_files('str')

    def check_rewrite(rewrite, uri):
        assert 'success' in client.conf(
            [
                {
                    "action": {
                        "rewrite": rewrite,
                        "share": f"`{temp_dir}/assets{uri}`",
                    },
                },
            ],
            'routes',
        )
        assert client.get()['status'] == 200

    check_rewrite('/str', '${uri}')
    check_rewrite('/str', '${vars.uri}')


def test_njs_variables_client():
    """Each name read from "vars" gives its own value."""
    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "routes"}},
            "routes": [
                {
                    "action": {
                        "return": 302,
                        "location": "`/${vars.arg_a}-${vars.header_x_b}"
                        "-${vars.cookie_c}-${vars.arg_a}`",
                    }
                }
            ],
        }
    )

    resp = client.get(
        url='/?a=one',
        headers={
            'Host': 'localhost',
            'X-B': 'two',
            'Cookie': 'c=three',
            'Connection': 'close',
        },
    )
    assert resp['headers']['Location'] == '/one-two-three-one'


def test_njs_variables_cacheable_access_log(findall, temp_dir):
    assert 'success' in client.conf({"return": 200}, 'routes/0/action')

    assert 'success' in client.conf(
        {
            'path': f'{temp_dir}/access.log',
            'format': '`${vars.host}, ${vars.status}\n`',
        },
        'access_log'
    ), 'access_log configure'

    reqs = 50
    for _ in range(reqs):
        client.get()

    assert len(findall(r'localhost, 200', 'access.log')) == reqs


def test_njs_headers_name_case(findall, wait_for_record, temp_dir):
    assert 'success' in client.conf({"return": 200}, 'routes/0/action')

    assert 'success' in client.conf(
        {
            'path': f'{temp_dir}/access.log',
            'format': '`${headers["X-Name"]} ${cookies.Foo}`',
        },
        'access_log',
    ), 'access_log configure'

    def get(fields):
        fields = {'Host': 'localhost', 'Connection': 'close', **fields}
        assert client.get(headers=fields)['status'] == 200

    # A header field name matches in any letter case.
    get({'X-Name': 'a'})
    get({'x-name': 'b'})
    get({'X-NAME': 'c'})

    # The first field with the name gives the value.
    get({'x-name': 'd', 'X-Name': 'e'})

    # A cookie name matches only in the same letter case.
    get({'X-Name': 'f', 'Cookie': 'foo=1'})
    get({'X-Name': 'end', 'Cookie': 'Foo=2'})

    assert wait_for_record(r'^end 2$', 'access.log') is not None

    assert findall(r'^.+$', 'access.log') == [
        'a undefined',
        'b undefined',
        'c undefined',
        'd undefined',
        'f undefined',
        'end 2',
    ]


def test_njs_result_no_string(skip_alert, wait_for_record):
    """A result that has no string form is an error, not a file name."""
    skip_alert(r'js exception:')

    for result in ('Object.create(null)', 'Symbol()'):
        set_share(f'"`` || {result}"')
        assert client.get()['status'] == 500, result

    assert wait_for_record(r'js exception: TypeError') is not None


def test_njs_invalid(skip_alert):
    skip_alert(r'js exception:')

    def check_invalid(template):
        assert 'error' in client.conf(template, 'routes/0/action/share')

    check_invalid('"`a"')
    check_invalid('"`a``"')
    check_invalid('"`a`/"')
    check_invalid('"`${vars.}`"')

    def check_invalid_resolve(template):
        assert 'success' in client.conf(template, 'routes/0/action/share')
        assert client.get()['status'] == 500

    check_invalid_resolve('"`${a}`"')
    check_invalid_resolve('"`${uri.a.a}`"')
    check_invalid_resolve('"`${vars.a.a}`"')


def test_njs_invalid_long_error():
    # The error text quotes the token, so it does not fit in the 2048-byte
    # buffer.  The validator read past the end of the buffer.
    resp = client.conf(
        '"`${(a ' + 'b' * 3000 + ')}`"', 'routes/0/action/share'
    )

    prefix = '"SyntaxError: Unexpected token "'

    # A NUL ends the text in the first buffer, so its last byte in the second
    # buffer is the space of ' in the "share" value.'.
    assert resp['detail'] == prefix + 'b' * (2047 - len(prefix)) + ' '
