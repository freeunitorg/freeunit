"""A unitd configured with --http1-module loads HTTP/1 from a file.

Each case starts its own unitd with its own modules directory and reads its
log.  The modules that must be refused are built at test time.  The cases
with the real module need build/lib/unit/modules/http1.proto.so, from
"./configure http1".
"""

import json
import os
import re
import signal
import socket
import subprocess
import time
from pathlib import Path

import pytest

from unit import port as port_map
from unit.applications.tls import ApplicationTLS
from unit.core_module import Unit
from unit.core_module import version
from unit.http import HTTP1
from unit.option import option

NOT_LOADED = 'HTTP/1 module is not loaded'


@pytest.fixture(scope='module', autouse=True)
def http1_module_build():
    if not Path(f'{option.current_dir}/build/sbin/unitd').is_file():
        pytest.skip('could not find unitd')

    if '--http1-module' not in version():
        pytest.skip('unitd is not configured with --http1-module')


@pytest.fixture()
def unit():
    instance = Unit()

    # Without its other modules a build logs alerts of its own.
    instance.copy('*.tls.so')
    instance.copy('http2*.proto.so')
    instance.copy('*.filter.so')

    yield instance

    instance.remove()


def real_module(unit):
    unit.copy('http1*.proto.so', 1)


def plain():
    return {
        'listeners': {f'*:{port_map.port(8081)}': {'pass': 'routes'}},
        'routes': [{'action': {'return': 200}}],
    }


def no_listeners():
    conf = plain()
    conf['listeners'] = {}

    return conf


def check_closed():
    with pytest.raises(ConnectionRefusedError):
        socket.create_connection(('127.0.0.1', port_map.port(8081)))


def check_refused(unit):
    resp = unit.conf(plain())
    assert NOT_LOADED in resp.get('detail', ''), resp

    check_closed()


def check_without_http1(unit, alert):
    """The control API works, listeners are refused, the log says why."""
    unit.start()

    check_refused(unit)

    assert 'success' in unit.conf(no_listeners()), 'no listeners'
    assert unit.request('get', '/config') == no_listeners(), 'stored'

    check_refused(unit)

    assert unit.request('get', '/config') == no_listeners(), 'not replaced'

    log = unit.text()
    assert len(re.findall(rf'\[alert\].+{alert}', log)) == 1, log
    assert not re.search(r'exited on signal', log), log
    assert not re.search(r'HTTP/1 module ".+" loaded', log), log


def test_http1_module_missing(unit):
    check_without_http1(
        unit,
        r'no HTTP/1 module: no accessible file matches '
        r'".+/http1\*\.proto\.so"',
    )


def test_http1_module_two_files(unit):
    for name in ('http1-a.proto.so', 'http1-b.proto.so'):
        Path(f'{unit.modules}/{name}').write_text('x', encoding='utf-8')

    check_without_http1(
        unit, r'more than one file matches .+-a\.proto\.so" and ".+-b\.proto'
    )


def test_http1_module_not_a_library(unit):
    Path(f'{unit.modules}/http1.proto.so').write_text(
        'not a library', encoding='utf-8'
    )

    check_without_http1(unit, r'failed to load HTTP/1 module ".+/http1\.')


@pytest.mark.parametrize('percent', [5, 30, 60, 95])
def test_http1_module_truncated(unit, percent):
    if option.system != 'Linux':
        pytest.skip('requires ELF')

    real_module(unit)

    module = Path(f'{unit.modules}/http1.proto.so')
    size = module.stat().st_size * percent // 100
    os.truncate(module, size)

    check_without_http1(
        unit, rf'\.proto\.so": the file is cut short: it has {size} bytes'
    )


def test_http1_module_no_table(unit):
    unit.cc('http1.proto.so', 'int  other_symbol = 1;\n')

    check_without_http1(
        unit, r'\.proto\.so": no "nxt_http_proto_module" symbol'
    )


def test_http1_module_wrong_version(unit):
    # A table of another version can end right after "version".
    unit.cc(
        'http1.proto.so',
        '__attribute__((visibility("default")))\n'
        'const unsigned int  nxt_http_proto_module = 1000;\n',
    )

    check_without_http1(unit, r'its table version is 1000, unitd needs \d+')


@pytest.mark.parametrize(
    ('source', 'reason'),
    [
        (
            'static const uint32_t  compat[] = { 1 };\n',
            r'4 bytes of compatibility data, unitd has \d+',
        ),
        (
            '#undef NXT_VERNUM\n'
            '#define NXT_VERNUM  1\n'
            'static const uint32_t  compat[] = NXT_HTTP_PROTO_LIB_COMPAT;\n',
            r'release 1, unitd is \d+; compatibility item 0 ',
        ),
        (
            '#undef NXT_HTTP_PROTO_LIB_OPTIONS\n'
            '#define NXT_HTTP_PROTO_LIB_OPTIONS  128\n'
            'static const uint32_t  compat[] = NXT_HTTP_PROTO_LIB_COMPAT;\n',
            r'compatibility item 2 is 128, unitd has \d+',
        ),
    ],
)
def test_http1_module_wrong_compat(unit, source, reason):
    unit.cc(
        'http1.proto.so',
        '#include <nxt_router.h>\n'
        '#include <nxt_http.h>\n'
        '#include <nxt_upstream.h>\n'
        f'{source}'
        'NXT_EXPORT const nxt_http_proto_lib_t  nxt_http_proto_module = {\n'
        '    .version = NXT_HTTP_PROTO_LIB_VERSION,\n'
        '    .compat_length = sizeof(compat),\n'
        '    .compat = compat,\n'
        '};\n',
    )

    check_without_http1(unit, rf'it was built for another unitd: .*{reason}')


def test_http1_module(unit):
    real_module(unit)
    unit.start()

    conf = plain()
    conf['listeners'][f'*:{port_map.port(8082)}'] = {
        'pass': 'routes/proxy',
    }
    conf['routes'] = {
        'main': [{'action': {'return': 200}}],
        'proxy': [
            {
                'action': {
                    'proxy': f'http://127.0.0.1:{port_map.port(8081)}',
                }
            }
        ],
    }
    conf['listeners'][f'*:{port_map.port(8081)}']['pass'] = 'routes/main'

    assert 'success' in unit.conf(conf), 'configuration'
    assert HTTP1().get(port=8081)['status'] == 200, 'listener'
    assert HTTP1().get(port=8082)['status'] == 200, 'proxy, the peer side'

    log = unit.text()
    assert len(re.findall(r'HTTP/1 module ".+" loaded', log)) == 1, log
    assert not re.search(r'\[alert\]', log), log

    if option.system != 'Linux':
        return

    # Only the router has it: the control API has a parser of its own.
    loaded = [
        title
        for pid, title in unit.processes().items()
        if '.proto.so' in Path(f'/proc/{pid}/maps').read_text()
    ]
    assert len(loaded) == 1 and 'router' in loaded[0], loaded


def test_http1_module_stored_configuration(unit):
    real_module(unit)
    unit.start()

    assert 'success' in unit.conf(plain()), 'configuration'
    assert HTTP1().get(port=8081)['status'] == 200, 'with the module'

    unit.stop()

    module = Path(f'{unit.modules}/http1.proto.so')
    module.rename(f'{unit.dir}/away')

    Path(unit.log).unlink()
    Path(unit.control).unlink(missing_ok=True)
    unit.start()

    log = unit.text()
    port = port_map.port(8081)
    skipped = rf'\[alert\].+not loaded: the listener ".+:{port}" is not opened'
    assert len(re.findall(skipped, log)) == 1, log
    assert not re.search(r'previous configuration', log), log
    assert not re.search(r'exited on signal', log), log

    check_closed()

    # The stored configuration is not lost, and a new one cannot keep it.
    assert unit.request('get', '/config') == plain(), 'kept'

    resp = unit.request('put', '/config/settings', '{}')
    assert NOT_LOADED in resp.get('detail', ''), resp

    unit.stop()

    Path(f'{unit.dir}/away').rename(module)
    Path(unit.control).unlink(missing_ok=True)
    unit.start()

    assert HTTP1().get(port=8081)['status'] == 200, 'the module is back'


def test_http1_module_router_restart(unit):
    """The controller learns the state from each new router."""
    if option.system != 'Linux':
        pytest.skip('requires /proc')

    def kill_router():
        old = [p for p, t in unit.processes().items() if 'router' in t]
        assert len(old) == 1, 'one router'

        started = unit.text().count('router started')
        os.kill(old[0], signal.SIGKILL)

        for _ in range(100):
            if unit.text().count('router started') > started:
                break

            time.sleep(0.1)

    real_module(unit)
    unit.start()

    assert 'success' in unit.conf(plain()), 'configuration'

    module = Path(f'{unit.modules}/http1.proto.so')
    module.rename(f'{unit.dir}/away')
    kill_router()

    # The request waits until the new router has the configuration.
    assert unit.request('get', '/config') == plain(), 'kept'
    check_refused(unit)
    assert unit.request('get', '/config') == plain(), 'still kept'

    Path(f'{unit.dir}/away').rename(module)
    kill_router()

    assert 'success' in unit.conf(plain()), 'accepted again'
    assert HTTP1().get(port=8081)['status'] == 200, 'the module is back'


def test_http1_module_controller_restart(unit):
    """A new controller keeps a configuration that has no open listener."""
    if option.system != 'Linux':
        pytest.skip('requires /proc')

    Path(f'{unit.dir}/state/conf.json').write_text(
        json.dumps(plain()), encoding='utf-8'
    )
    unit.start()

    assert unit.request('get', '/config') == plain(), 'stored'

    old = [p for p, t in unit.processes().items() if 'controller' in t]
    assert len(old) == 1, 'one controller'

    os.kill(old[0], signal.SIGKILL)

    for _ in range(100):
        new = [p for p, t in unit.processes().items() if 'controller' in t]

        if new and new != old:
            break

        time.sleep(0.1)

    assert unit.request('get', '/config') == plain(), 'kept'
    check_refused(unit)
    assert unit.request('get', '/config') == plain(), 'still kept'


def test_http1_module_with_tls_module(unit):
    if '--tls-module' not in version():
        pytest.skip('unitd is not configured with --tls-module')

    unit.copy('*.tls.so', 1)
    real_module(unit)
    unit.start()

    crt, key = f'{unit.dir}/cert.crt', f'{unit.dir}/cert.key'
    subprocess.check_output(
        [
            *('openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes'),
            *('-days', '1', '-subj', '/CN=localhost'),
            *('-keyout', key, '-out', crt),
        ],
        stderr=subprocess.STDOUT,
    )

    resp = unit.request(
        'put',
        '/certificates/default',
        Path(crt).read_text() + Path(key).read_text(),
    )
    assert 'success' in resp, resp

    conf = plain()
    conf['listeners'][f'*:{port_map.port(8082)}'] = {
        'pass': 'routes',
        'tls': {'certificate': 'default'},
    }
    assert 'success' in unit.conf(conf), 'configuration'
    assert HTTP1().get(port=8081)['status'] == 200, 'plain request'
    assert ApplicationTLS().get_ssl(port=8082)['status'] == 200, 'TLS request'

    # Without the HTTP/1 module the listener with "tls" is not opened either.
    unit.stop()
    Path(f'{unit.modules}/http1.proto.so').unlink()
    Path(unit.log).unlink()
    Path(unit.control).unlink(missing_ok=True)
    unit.start()

    log = unit.text()
    assert len(re.findall(r'the listener ".+" is not opened', log)) == 2, log
    assert re.search(r'TLS module ".+" loaded', log), log
    assert unit.request('get', '/config') == conf, 'kept'
