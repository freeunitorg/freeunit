#!/usr/bin/env python3
"""Writes the fixtures of test_upgrade_state.py from a build of a release.

Usage, in a checkout of the release, after "./configure --openssl",
"./configure python" and make:

    python3 /path/to/test/upgrade/generate.py [--user USER] [NAME ...]

The build is ./build of the current directory, and the fixtures go to the
directory of this script: <release>/<NAME>/, see test/unit/upgrade.py.
Without names all of them are written.  The run needs the ports 8080 to
8085 and the "openssl" command, and no secret: the certificate is made for
the run and is not kept.

For each fixture the script starts the unitd of the build on an empty state
directory, puts the configuration with the control API, sends the probes,
stops unitd with SIGQUIT and copies conf.json and "version" as unitd left
them.  Only the directory of the run is replaced, with "@TEMP@".

A fixture is the behaviour of the release, right or wrong.  Do not edit one
by hand: change the configuration or the probes here and run the script
again with a build of the same release.
"""

import argparse
import json
import os
import re
import shutil
import signal
import ssl
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent

sys.path.insert(0, str(HERE.parent))

from unit import upgrade  # noqa: E402
from unit.http import HTTP1  # noqa: E402
from unit.option import option  # noqa: E402

option.detailed = False

client = HTTP1()


def route(name, match=None, **action):
    """A route that is known by its "X-Route" response header."""
    action.setdefault('response_headers', {})['X-Route'] = name

    return {'match': match, 'action': action} if match else {'action': action}


def get(url, port=8080, **request):
    return {'url': url, 'port': port, **request}


def core(temp):
    """Listeners, routes, static files, a proxy, upstreams and settings."""

    main = [
        route('exact', {'uri': '/exact'}, **{'return': 200}),
        route(
            'patterns',
            {'uri': ['/multi/a', '/multi/b*', '!/multi/blocked', '*.Suffix']},
            **{'return': 200},
        ),
        route(
            'method',
            {'uri': '/method', 'method': ['POST', 'PUT', '!GET']},
            **{'return': 201},
        ),
        route('method-other', {'uri': '/method'}, **{'return': 405}),
        route(
            'host',
            {'host': ['upgrade.example.com', '*.wild.example.com']},
            **{'return': 200},
        ),
        route('scheme', {'scheme': 'https'}, **{'return': 200}),
        route(
            'arguments',
            {'arguments': {'key': 'value', 'flag': '!off', 'enc%6fded': '*'}},
            **{'return': 200},
        ),
        route('query', {'query': ['plain=1', 'q=*&r=2']}, **{'return': 200}),
        route(
            'headers',
            {'headers': [{'X-Token': 'abc*'}, {'X-Alt': 'yes', 'X-Two': '!no'}]},
            **{'return': 200},
        ),
        route('cookies', {'cookies': {'session': 's*'}}, **{'return': 200}),
        route(
            'source',
            {
                'source': [
                    '10.0.0.0/8',
                    '192.168.0.1-192.168.0.9',
                    '!10.9.0.0/16',
                    '2001:db8::/32',
                    '203.0.113.7',
                ]
            },
            **{'return': 200},
        ),
        route('destination', {'destination': '*:8082'}, **{'return': 200}),
        route('if', {'uri': '/if', 'if': '$arg_on'}, **{'return': 200}),
        route(
            'redirect',
            {'uri': '/redirect/*'},
            **{'return': 301, 'location': 'https://$host$uri?from=$arg_from'},
        ),
        route(
            'rewrite',
            {'uri': '/rewrite/*'},
            rewrite='/rewritten$uri',
            **{'pass': 'routes/backend'},
        ),
        route('proxy', {'uri': '/proxy/*'}, proxy='http://127.0.0.1:8081'),
        route(
            'upstream', {'uri': '/upstream/*'}, **{'pass': 'upstreams/pool'}
        ),
        route(
            'static',
            {'uri': '/static/*'},
            share=[f'{temp}/www$uri', f'{temp}/www/alt$uri'],
            index='index.upg',
            types=['text/*', '!text/x-none'],
            chroot=f'{temp}/www',
            follow_symlinks=True,
            traverse_mounts=True,
            fallback={
                'return': 404,
                'response_headers': {'X-Route': 'static-fallback'},
            },
        ),
        route(
            'pass-variable', {'uri': '/to/*'}, **{'pass': 'routes/$arg_to'}
        ),
    ]

    backend = [
        route(
            'backend',
            response_headers={
                'X-Backend-Uri': '$uri',
                'X-Backend-Method': '$method',
                'X-Backend-Request-Uri': '$request_uri',
                'X-Backend-Arg': '$arg_a',
                'X-Backend-Header': '$header_x_probe',
                'X-Backend-Cookie': '$cookie_c',
                'X-Backend-Host': '$host',
                'X-Unset': None,
            },
            **{'return': 200},
        )
    ]

    conf = {
        'settings': {
            'listen_threads': 2,
            'http': {
                'header_read_timeout': 30,
                'body_read_timeout': 30,
                'send_timeout': 30,
                'idle_timeout': 180,
                'max_body_size': 8388608,
                'large_header_buffer_size': 8192,
                'large_header_buffers': 4,
                'body_buffer_size': 16384,
                'body_temp_path': temp,
                'discard_unsafe_fields': True,
                'log_route': True,
                'server_version': False,
                'chunked_transform': True,
                'static': {'mime_types': {'text/x-upgrade': ['.upg']}},
                'websocket': {
                    'read_timeout': 60,
                    'keepalive_interval': 30,
                    'max_frame_size': 1048576,
                },
            },
        },
        'access_log': {
            'path': f'{temp}/access.log',
            'format': '$remote_addr "$request_line" $status $body_bytes_sent',
            'if': '!$arg_nolog',
        },
        'listeners': {
            '*:8080': {'pass': 'routes/main'},
            '127.0.0.1:8081': {'pass': 'routes/backend'},
            '127.0.0.1:8082': {'pass': 'routes/main', 'backlog': 128},
            '127.0.0.1:8083': {'pass': 'upstreams/pool'},
            '127.0.0.1:8084': {
                'pass': 'routes/main',
                'forwarded': {
                    'client_ip': 'X-Forwarded-For',
                    'protocol': 'X-Forwarded-Proto',
                    'source': ['127.0.0.1'],
                    'recursive': False,
                },
            },
            '127.0.0.1:8085': {
                'pass': 'routes/main',
                'client_ip': {'header': 'X-Real-IP', 'source': '127.0.0.0/8'},
            },
            f'unix:{temp}/upgrade.sock': {'pass': 'routes/main'},
        },
        'routes': {
            'main': main,
            'backend': backend,
            'second': [route('second', **{'return': 200})],
        },
        'upstreams': {
            'pool': {
                'servers': {'127.0.0.1:8081': {'weight': 2}, '127.0.0.1:8082': {}}
            }
        },
    }

    probes = [
        get('/exact'),
        get('/exact/'),
        get('/EXACT'),
        get('/multi/a'),
        get('/multi/b-and-more'),
        get('/multi/blocked'),
        get('/file.suffix'),
        get('/file.Suffix'),
        get('/method', method='POST', body_size=100),
        get('/method', method='PUT'),
        get('/method'),
        get('/method', method='DELETE'),
        get('/', headers={'Host': 'upgrade.example.com'}),
        get('/', headers={'Host': 'UPGRADE.example.com.'}),
        get('/', headers={'Host': 'a.wild.example.com'}),
        get('/', headers={'Host': 'other.example.com'}),
        get('/?key=value'),
        get('/?key=value&flag=off'),
        get('/?enc%6fded=1&key=value&flag=on'),
        get('/?encoded=1&key=value&flag=on&more=1'),
        get('/?encoded=1&key=other&flag=on'),
        get('/?plain=1'),
        get('/?q=x&r=2'),
        get('/', headers={'Host': 'localhost', 'X-Token': 'abcdef'}),
        get('/', headers={'Host': 'localhost', 'X-Alt': 'yes', 'X-Two': 'no'}),
        get('/', headers={'Host': 'localhost', 'X-Alt': 'yes'}),
        get('/', headers={'Host': 'localhost', 'X-Alt': 'yes', 'X-Two': 'so'}),
        get('/', headers={'Host': 'localhost', 'Cookie': 'a=b; session=s1'}),
        get('/', headers={'Host': 'localhost', 'Cookie': 'session=t1'}),
        # "forwarded": the address and the scheme come from the headers.
        get(
            '/',
            port=8084,
            headers={'Host': 'localhost', 'X-Forwarded-For': '10.1.2.3'},
        ),
        get(
            '/',
            port=8084,
            headers={'Host': 'localhost', 'X-Forwarded-For': '10.9.2.3'},
        ),
        get(
            '/',
            port=8084,
            headers={'Host': 'localhost', 'X-Forwarded-Proto': 'https'},
        ),
        get('/', headers={'Host': 'localhost', 'X-Forwarded-For': '10.1.2.3'}),
        # The older "client_ip" option of a listener.
        get(
            '/',
            port=8085,
            headers={'Host': 'localhost', 'X-Real-IP': '192.168.0.5'},
        ),
        get(
            '/',
            port=8085,
            headers={'Host': 'localhost', 'X-Real-IP': '2001:db8::1'},
        ),
        get(
            '/',
            port=8085,
            headers={'Host': 'localhost', 'X-Real-IP': '203.0.113.7'},
        ),
        get('/', port=8082),
        get('/if?on=1'),
        get('/if?on=0'),
        get('/if'),
        get('/redirect/there?from=here', headers={'Host': 'example.org'}),
        get(
            '/rewrite/path?a=1',
            headers={'Host': 'localhost', 'X-Probe': 'p', 'Cookie': 'c=d'},
        ),
        get('/proxy/path?b=2'),
        get('/proxy/path', method='POST', body_size=70000),
        get('/upstream/x', repeat=6),
        get('/x', port=8083, repeat=6),
        get('/static/hello.txt'),
        get('/static/hello.txt', method='HEAD'),
        get('/static/hello.txt', headers={'Host': 'localhost', 'Range': 'bytes=1-3'}),
        get('/static/hello.txt', method='POST', body='z'),
        get('/static/page.html'),
        get('/static/dir/'),
        get('/static/dir'),
        get('/static/second.txt'),
        get('/static/data.json'),
        get('/static/missing.txt'),
        get('/static/../static/hello.txt'),
        get('/static/%2e%2e/%2e%2e/etc/passwd'),
        get('/to/second?to=second'),
        get('/to/missing?to=missing'),
        get('/nothing'),
        get('/exact', unix=f'{temp}/upgrade.sock'),
        get('/exact', headers={'Host': 'localhost', 'Bad Field': 'x'}),
        get('/exact?nolog=1'),
    ]

    for probe in probes:
        if 'unix' in probe:
            del probe['port']

    return conf, probes


def addresses(temp):
    """Address patterns that 1.37.3 took and a later control API refuses or
    reads in another way: a short IPv4 address with a prefix."""

    conf = {
        'listeners': {
            '127.0.0.1:8080': {
                'pass': 'routes',
                'client_ip': {'header': 'X-Real-IP', 'source': '127.0.0.1'},
            }
        },
        'routes': [
            route('short-16', {'source': '192.168/16'}, **{'return': 200}),
            route('short-8', {'source': '10.0.0/8'}, **{'return': 200}),
            route('octet', {'source': '127.0.0.300/1'}, **{'return': 200}),
            route('zero', {'uri': '/zero', 'source': '0/0'}, **{'return': 200}),
            route(
                'not-zero', {'uri': '/zero', 'source': '!0.0/0'}, **{'return': 200}
            ),
            route(
                'destination',
                {'uri': '/destination', 'destination': '127.0/8'},
                **{'return': 200},
            ),
            route('none', **{'return': 200}),
        ],
    }

    def probe(url, address):
        return get(url, headers={'Host': 'localhost', 'X-Real-IP': address})

    probes = [
        probe('/', '10.1.2.3'),
        probe('/', '255.1.2.3'),
        probe('/', '192.168.1.1'),
        probe('/', '255.255.1.1'),
        probe('/', '127.0.0.1'),
        probe('/', '128.0.0.1'),
        probe('/', '8.8.8.8'),
        probe('/zero', '8.8.8.8'),
        probe('/zero', '2001:db8::1'),
        probe('/destination', '8.8.8.8'),
    ]

    return conf, probes


def regex(temp):
    """Regular expressions in routes."""

    conf = {
        'listeners': {'*:8080': {'pass': 'routes'}},
        'routes': [
            route('uri', {'uri': '~^/item/[0-9]+$'}, **{'return': 200}),
            route('host', {'host': '~^v[0-9]+\\.example\\.com$'}, **{'return': 200}),
            route(
                'header',
                {'headers': {'User-Agent': ['~curl/[78]', '!~bot']}},
                **{'return': 200},
            ),
            route('none', **{'return': 404}),
        ],
    }

    probes = [
        get('/item/42'),
        get('/item/x'),
        get('/ITEM/42'),
        get('/', headers={'Host': 'v2.example.com'}),
        get('/', headers={'Host': 'localhost', 'User-Agent': 'curl/8.1'}),
        get('/', headers={'Host': 'localhost', 'User-Agent': 'curl/8.1 bot'}),
    ]

    return conf, probes


def tls(temp):
    """A listener with a certificate from the state directory."""

    conf = {
        'listeners': {
            '*:8080': {
                'pass': 'routes',
                'tls': {
                    'certificate': [upgrade.CERTIFICATE],
                    'conf_commands': {'MinProtocol': 'TLSv1.2'},
                    'session': {
                        'cache_size': 10240,
                        'timeout': 60,
                        'tickets': False,
                    },
                },
            },
            '127.0.0.1:8081': {
                'pass': 'routes',
                'tls': {'certificate': upgrade.CERTIFICATE},
            },
            '127.0.0.1:8082': {'pass': 'routes'},
        },
        'routes': [
            route('https', {'scheme': 'https'}, **{'return': 200}),
            route('http', **{'return': 200}),
        ],
    }

    probes = [
        get('/', tls=True),
        get('/', port=8081, tls=True),
        get('/', port=8082),
    ]

    return conf, probes


def python(temp):
    """Python applications: WSGI, targets and ASGI."""

    common = {
        'type': 'python',
        'path': f'{temp}/app',
        'working_directory': f'{temp}/app',
    }

    conf = {
        'listeners': {
            '*:8080': {'pass': 'routes'},
            # The syntax of a listener before "pass".
            '127.0.0.1:8081': {'application': 'wsgi'},
            '127.0.0.1:8082': {'pass': 'applications/targets/b'},
        },
        'routes': [
            route('wsgi', {'uri': '/wsgi/*'}, **{'pass': 'applications/wsgi'}),
            route(
                'target', {'uri': '/a/*'}, **{'pass': 'applications/targets/a'}
            ),
            route('asgi', {'uri': '/asgi/*'}, **{'pass': 'applications/asgi'}),
            route(
                'rewrite',
                {'uri': '/rewrite/*'},
                rewrite='/rewritten$uri',
                **{'pass': 'applications/wsgi'},
            ),
            route(
                'variable',
                {'uri': '/app/*'},
                **{'pass': 'applications/$arg_app'},
            ),
            # Static files first, the application for the rest.
            route(
                'share',
                share=f'{temp}/www$uri',
                fallback={'pass': 'applications/wsgi'},
            ),
        ],
        'applications': {
            'wsgi': {
                **common,
                'module': 'wsgi',
                'processes': {'max': 2, 'spare': 1, 'idle_timeout': 20},
                'limits': {'timeout': 30, 'requests': 1000},
                'environment': {'UPGRADE_FIXTURE': 'stored'},
                'threads': 2,
                'thread_stack_size': 1048576,
                'stdout': f'{temp}/wsgi.out',
                'stderr': f'{temp}/wsgi.err',
            },
            'targets': {
                **common,
                'path': [f'{temp}/app', f'{temp}/www'],
                'processes': 1,
                'targets': {
                    'a': {'module': 'wsgi', 'callable': 'target_a'},
                    'b': {
                        'module': 'wsgi',
                        'callable': 'target_b',
                        'prefix': '/b',
                    },
                },
            },
            'asgi': {
                **common,
                'module': 'asgi',
                'protocol': 'asgi',
                'processes': {'max': 1, 'spare': 0},
            },
        },
    }

    probes = [
        get('/wsgi/path?x=1', headers={'Host': 'localhost', 'X-Probe': 'p'}),
        get(
            '/wsgi/post',
            method='POST',
            body_size=100000,
            headers={'Host': 'localhost', 'Content-Type': 'text/x-probe'},
        ),
        get('/wsgi/%2Fenc%20oded?a=%20b'),
        get('/a/path'),
        get('/asgi/path?y=2'),
        get('/asgi/post', method='POST', body_size=100000),
        get('/rewrite/path?z=3'),
        get('/app/x?app=wsgi'),
        get('/app/x?app=missing'),
        get('/static/hello.txt'),
        get('/static/hello.txt', method='POST', body='d'),
        get('/no/such/file?q=1'),
        get('/no/such/file', method='POST', body_size=10),
        get('/legacy?l=1', port=8081),
        get('/b/path', port=8082),
        get('/other', port=8082),
    ]

    return conf, probes


FIXTURES = {
    'core': core,
    'addresses': addresses,
    'regex': regex,
    'tls': tls,
    'python': python,
}


def control(sock, method, url, body=None):
    resp = client.http(
        method, url=url, sock_type='unix', addr=sock, body=body or b''
    )

    assert resp['status'] == 200, f'{method} {url}: {resp["body"]}'


def certificate(temp, sock):
    """Makes a certificate for the run and uploads it."""

    subprocess.run(
        [
            'openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
            '-subj', '/CN=localhost/', '-days', '2',
            '-keyout', f'{temp}/run.key', '-out', f'{temp}/run.crt',
        ],
        check=True,
        capture_output=True,
    )

    bundle = Path(f'{temp}/run.crt').read_bytes()
    bundle += Path(f'{temp}/run.key').read_bytes()

    control(sock, 'PUT', f'/certificates/{upgrade.CERTIFICATE}', bundle)


def generate(name, unitd, modules, user):
    temp = tempfile.mkdtemp(prefix='unit-upgrade-')
    os.chmod(temp, 0o777)

    for part in ('www', 'app'):
        shutil.copytree(HERE / 'files' / part, f'{temp}/{part}')

    state = Path(temp, 'state')
    state.mkdir()

    sock = f'{temp}/control.unit.sock'

    args = [
        unitd, '--no-daemon', '--modulesdir', modules, '--statedir', state,
        '--pid', f'{temp}/unit.pid', '--log', f'{temp}/unit.log',
        '--control', f'unix:{sock}', '--tmpdir', temp,
    ]

    if user:
        args += ['--user', user]

    process = subprocess.Popen(args, start_new_session=True)

    try:
        for _ in range(100):
            if Path(sock).exists():
                break

            time.sleep(0.1)

        conf, probes = FIXTURES[name](temp)

        context = None

        if name == 'tls':
            certificate(temp, sock)

            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE

        control(sock, 'PUT', '/config', json.dumps(conf))

        probes = [
            {'request': probe, 'answer': upgrade.ask(client, probe, context)}
            for probe in probes
        ]

    finally:
        os.killpg(process.pid, signal.SIGQUIT)
        status = process.wait(30)

    log = Path(temp, 'unit.log').read_text(encoding='utf-8')
    alerts = [
        line
        for line in log.splitlines()
        if '[alert]' in line and not re.search(r'sendmsg.+failed', line)
    ]

    assert status == 0, f'unitd exited with {status}'
    assert not alerts, '\n'.join(alerts)

    return temp, probes


def write(release, name, temp, probes):
    target = HERE / release / name
    target.mkdir(parents=True, exist_ok=True)

    here = temp.encode()
    placeholder = upgrade.PLACEHOLDER.encode()

    stored = Path(temp, 'state', 'conf.json').read_bytes()
    assert placeholder not in stored

    (target / 'conf.json').write_bytes(stored.replace(here, placeholder))
    shutil.copyfile(Path(temp, 'state', 'version'), target / 'version')

    text = json.dumps(probes, indent=1, ensure_ascii=False) + '\n'
    (target / 'probes.json').write_bytes(
        text.encode().replace(here, placeholder)
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--user', help='the --user of unitd')
    parser.add_argument('names', nargs='*', metavar='NAME')
    args = parser.parse_args()

    build = Path('build').resolve()
    unitd = f'{build}/sbin/unitd'

    version = subprocess.run(
        [unitd, '--version'],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=True,
    ).stdout
    release = re.search(r'unit version: (\S+)', version).group(1)

    for name in args.names or FIXTURES:
        temp, probes = generate(
            name, unitd, f'{build}/lib/unit/modules', args.user
        )

        write(release, name, temp, probes)
        shutil.rmtree(temp)

        print(f'{release}/{name}: {len(probes)} probes')


if __name__ == '__main__':
    main()
