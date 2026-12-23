"""A unitd configured with --tls-module loads its TLS code from a file.

Each case starts its own unitd with its own modules directory and reads its
log.  The modules that must be refused are built at test time.  The cases
with the real module need build/lib/unit/modules/*.tls.so, from
"./configure openssl".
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
from unit.http import HTTP1
from unit.option import option

NOT_LOADED = 'TLS module is not loaded'


@pytest.fixture(scope='module', autouse=True)
def tls_module_build():
    unitd = f'{option.current_dir}/build/sbin/unitd'

    if not Path(unitd).is_file():
        pytest.skip('could not find unitd')

    version = subprocess.check_output(
        [unitd, '--version'], stderr=subprocess.STDOUT
    ).decode()

    if '--tls-module' not in version:
        pytest.skip('unitd is not configured with --tls-module')


def real_module(unit):
    unit.copy('*.tls.so', 1)
    unit.copy('python*.unit.so')


@pytest.fixture()
def unit():
    instance = Unit()
    instance.copy_http1()

    yield instance

    instance.remove()


def plain():
    return {
        'listeners': {f'*:{port_map.port(8081)}': {'pass': 'routes'}},
        'routes': [{'action': {'return': 200}}],
    }


def with_tls():
    conf = plain()
    conf['listeners'][f'*:{port_map.port(8082)}'] = {
        'pass': 'routes',
        'tls': {'certificate': 'default'},
    }

    return conf


def check_without_tls(unit, alert, *options):
    """unitd serves plain HTTP, refuses TLS and says why in the log."""
    unit.start(*options)

    assert 'success' in unit.conf(plain()), 'plain configuration'
    assert HTTP1().get(port=8081)['status'] == 200, 'plain request'

    resp = unit.conf(with_tls())
    assert NOT_LOADED in resp.get('detail', ''), resp

    resp = unit.request('put', '/certificates/default', 'x')
    assert NOT_LOADED in resp.get('error', ''), resp

    for method in ('get', 'delete'):
        resp = unit.request(method, '/certificates/default')
        assert NOT_LOADED in resp.get('error', ''), resp

    assert HTTP1().get(port=8081)['status'] == 200, 'still serves'

    log = unit.text()
    assert re.search(rf'\[alert\].+{alert}', log), log
    assert not re.search(r'exited on signal', log), log


def test_tls_module_missing(unit):
    check_without_tls(
        unit, r'no TLS module: no accessible file matches ".+\*\.tls\.so"'
    )


def test_tls_module_two_files(unit):
    for name in ('a.tls.so', 'b.tls.so'):
        Path(f'{unit.modules}/{name}').write_text('x', encoding='utf-8')

    check_without_tls(
        unit,
        r'more than one file matches .+a\.tls\.so" and ".+b\.tls\.so',
    )


def test_tls_module_option(unit):
    """--tls-module loads the named file and leaves the others alone."""
    real_module(unit)
    module = next(Path(unit.modules).glob('*.tls.so'))
    Path(f'{unit.modules}/other.tls.so').write_text('x', encoding='utf-8')

    unit.start('--tls-module', module.name[: -len('.tls.so')])

    resp = unit.request('put', '/certificates/default', certificate(unit))
    assert 'success' in resp, resp
    assert 'success' in unit.conf(with_tls()), 'TLS configuration'

    log = unit.text()
    assert re.search(rf'TLS module ".+/{module.name}" loaded', log), log
    assert 'other.tls.so' not in log, log


def test_tls_module_option_missing(unit):
    real_module(unit)

    check_without_tls(
        unit,
        r'failed to load TLS module ".+/none\.tls\.so": open\(\) failed',
        '--tls-module',
        'none',
    )


@pytest.mark.parametrize('name', ['', '../openssl'])
def test_tls_module_option_invalid(unit, name):
    result = subprocess.run(
        [f'{option.current_dir}/build/sbin/unitd', '--tls-module', name],
        check=False,
        capture_output=True,
        timeout=30,
    )

    assert result.returncode == 1, 'exit status'
    assert b'"--tls-module" requires a module name' in result.stderr


def test_tls_module_not_a_library(unit):
    Path(f'{unit.modules}/bad.tls.so').write_text(
        'not a library', encoding='utf-8'
    )

    check_without_tls(unit, r'failed to load TLS module ".+/bad\.tls\.so": ')


@pytest.mark.parametrize('percent', [5, 30, 60, 95])
def test_tls_module_truncated(unit, percent):
    if option.system != 'Linux':
        pytest.skip('requires ELF')

    real_module(unit)

    module = next(Path(unit.modules).glob('*.tls.so'))
    size = module.stat().st_size * percent // 100
    os.truncate(module, size)

    check_without_tls(
        unit, rf'\.tls\.so": the file is cut short: it has {size} bytes'
    )


def test_tls_module_undefined_symbol(unit):
    unit.cc(
        'bad.tls.so',
        'extern void no_such_function(void);\n'
        'void (*nxt_tls_module)(void) = no_such_function;\n'
    )

    check_without_tls(unit, r'failed to load TLS module .+no_such_function')


def test_tls_module_no_table(unit):
    unit.cc('bad.tls.so', 'int  other_symbol = 1;\n')

    check_without_tls(unit, r'bad\.tls\.so": no "nxt_tls_module" symbol')


def test_tls_module_wrong_version(unit):
    # A table of another version can end right after "version".
    unit.cc(
        'bad.tls.so',
        '__attribute__((visibility("default")))\n'
        'const unsigned int  nxt_tls_module = 1000;\n'
    )

    check_without_tls(
        unit, r'bad\.tls\.so": its table version is 1000, unitd needs \d+'
    )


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
            'static const uint32_t  compat[] = NXT_TLS_LIB_COMPAT;\n',
            r'release 1, unitd is \d+',
        ),
    ],
)
def test_tls_module_wrong_compat(unit, source, reason):
    unit.cc(
        'bad.tls.so',
        '#include <nxt_main.h>\n'
        f'{source}'
        'NXT_EXPORT const nxt_tls_lib_t  nxt_tls_module = {\n'
        '    NXT_TLS_LIB_VERSION, sizeof(compat), compat,\n'
        '};\n'
    )

    check_without_tls(unit, rf'bad\.tls\.so": it was built for .+{reason}')


def certificate(unit):
    crt = f'{unit.dir}/cert.crt'
    key = f'{unit.dir}/cert.key'

    subprocess.check_output(
        [
            'openssl',
            'req',
            '-x509',
            '-newkey',
            'rsa:2048',
            '-nodes',
            '-days',
            '1',
            '-subj',
            '/CN=localhost',
            '-keyout',
            key,
            '-out',
            crt,
        ],
        stderr=subprocess.STDOUT,
    )

    return Path(crt).read_text() + Path(key).read_text()


def test_tls_module_truncated_no_sections(unit):
    """The segments alone show that a file is cut short."""
    if option.system != 'Linux':
        pytest.skip('requires ELF')

    real_module(unit)
    module = next(Path(unit.modules).glob('*.tls.so'))
    data = bytearray(module.read_bytes())

    if data[4] != 2 or data[5] != 1:
        pytest.skip('requires a 64-bit little-endian ELF')

    # e_shoff, e_shnum and e_shstrndx
    data[0x28:0x30] = bytes(8)
    data[0x3C:0x40] = bytes(4)

    phoff = int.from_bytes(data[0x20:0x28], 'little')
    phnum = int.from_bytes(data[0x38:0x3A], 'little')
    end = 0

    for i in range(phnum):
        ph = data[phoff + i * 56 : phoff + (i + 1) * 56]

        if int.from_bytes(ph[:4], 'little') == 1:
            offset = int.from_bytes(ph[8:16], 'little')
            end = max(end, offset + int.from_bytes(ph[32:40], 'little'))

    module.write_bytes(data[: end // 2])

    check_without_tls(unit, r'failed to load TLS module .+ is cut short')


def test_tls_module_router_without(unit):
    """A router that lost its module does not report success for "tls"."""
    if option.system != 'Linux':
        pytest.skip('requires /proc')

    real_module(unit)
    unit.start()

    resp = unit.request('put', '/certificates/default', certificate(unit))
    assert 'success' in resp, resp
    assert 'success' in unit.conf(with_tls()), 'TLS configuration'

    for module in Path(unit.modules).glob('*.tls.so'):
        module.unlink()

    router = next(
        pid for pid, title in unit.processes().items() if 'router' in title
    )
    os.kill(router, signal.SIGKILL)

    for _ in range(100):
        if 'the listener is not opened' in unit.text():
            break

        time.sleep(0.1)

    assert 'the listener is not opened' in unit.text(), unit.text()

    for _ in range(50):
        try:
            assert HTTP1().get(port=8081)['status'] == 200, 'plain listener'
            break
        except ConnectionRefusedError:
            time.sleep(0.1)

    conf = with_tls()
    conf['settings'] = {}

    resp = unit.conf(conf)
    assert 'error' in resp, resp
    assert unit.request('get', '/config') == with_tls(), 'kept'


def test_tls_module_controller_restart(unit):
    """A controller that starts again keeps the running configuration."""
    if option.system != 'Linux':
        pytest.skip('requires /proc')

    real_module(unit)
    unit.start()

    resp = unit.request('put', '/certificates/default', certificate(unit))
    assert 'success' in resp, resp
    assert 'success' in unit.conf(with_tls()), 'TLS configuration'

    unit.stop()

    for module in Path(unit.modules).glob('*.tls.so'):
        module.unlink()

    Path(unit.log).unlink()
    Path(unit.control).unlink(missing_ok=True)
    unit.start()

    controller = next(
        pid for pid, title in unit.processes().items() if 'controller' in title
    )
    os.kill(controller, signal.SIGKILL)

    # The router skips the listener again.
    for _ in range(100):
        if unit.text().count('the listener is not opened') == 2:
            break

        time.sleep(0.1)

    log = unit.text()
    assert log.count('the listener is not opened') == 2, log
    assert 'failed to apply previous configuration' not in log, log

    assert unit.request('get', '/config') == with_tls(), 'kept'
    assert HTTP1().get(port=8081)['status'] == 200, 'plain listener'


def test_tls_module_stored_empty_tls(unit):
    """A stored "tls" without a certificate is not served in clear text."""
    conf = with_tls()
    conf['listeners'][f'*:{port_map.port(8082)}']['tls'] = {}
    Path(f'{unit.dir}/state/conf.json').write_text(
        json.dumps(conf), encoding='utf-8'
    )

    unit.start()

    assert HTTP1().get(port=8081)['status'] == 200, 'plain listener works'

    with pytest.raises(ConnectionRefusedError):
        socket.create_connection(('127.0.0.1', port_map.port(8082)))

    assert 'certificates' not in unit.request('get', '/'), 'not read'


def test_tls_module_stored_configuration(unit):
    real_module(unit)
    unit.start()

    resp = unit.request('put', '/certificates/default', certificate(unit))
    assert 'success' in resp, resp
    assert 'success' in unit.conf(with_tls()), 'TLS configuration'

    unit.stop()

    for module in Path(unit.modules).glob('*.tls.so'):
        module.unlink()

    Path(unit.log).unlink()
    Path(unit.control).unlink(missing_ok=True)
    unit.start()

    log = unit.text()
    port = port_map.port(8082)
    refused = rf'\[alert\].+:{port}" has "tls", but the TLS module is not'
    assert len(re.findall(refused, log)) == 1, log
    assert not re.search(r'previous configuration is invalid', log), log
    assert not re.search(r'exited on signal', log), log

    assert HTTP1().get(port=8081)['status'] == 200, 'plain listener works'

    # Neither in clear text nor with TLS.
    with pytest.raises(ConnectionRefusedError):
        socket.create_connection(('127.0.0.1', port_map.port(8082)))

    # The stored configuration is not lost.
    assert unit.request('get', '/config') == with_tls(), 'kept'

    resp = unit.request('put', '/config/settings', '{}')
    assert NOT_LOADED in resp.get('detail', ''), resp

    assert 'success' in unit.conf(plain()), 'a later configuration'
    assert HTTP1().get(port=8081)['status'] == 200, 'plain request'


def test_tls_module_processes(unit):
    if option.system != 'Linux':
        pytest.skip('requires /proc/PID/maps')

    real_module(unit)

    if not list(Path(unit.modules).glob('python*.unit.so')):
        pytest.skip('requires a Python module')

    unit.start()

    resp = unit.request('put', '/certificates/default', certificate(unit))
    assert 'success' in resp, resp

    conf = with_tls()
    conf['routes'] = [{'action': {'pass': 'applications/empty'}}]
    conf['applications'] = {
        'empty': {
            'type': 'python',
            'path': f'{option.test_dir}/python/empty',
            'module': 'wsgi',
        }
    }
    assert 'success' in unit.conf(conf), 'configuration'
    assert HTTP1().get(port=8081)['status'] == 200, 'application runs'
    assert ApplicationTLS().get_ssl(port=8082)['status'] == 200, 'TLS request'

    loaded = {}

    for pid, title in unit.processes().items():
        maps = Path(f'/proc/{pid}/maps').read_text()
        role = next(
            (
                role
                for role in (
                    'main',
                    'controller',
                    'router',
                    'prototype',
                    'application',
                )
                if re.search(rf'\b{role}\b', title)
            ),
            title,
        )
        loaded[role] = '.tls.so' in maps

        if role == 'main':
            assert 'libssl' not in maps, 'main has no TLS library'

    assert loaded == {
        'main': False,
        'controller': True,
        'router': True,
        'prototype': False,
        'application': False,
    }
