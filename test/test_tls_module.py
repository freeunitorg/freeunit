"""A unitd configured with --tls-module loads its TLS code from a file.

Each case starts its own unitd with its own modules directory and reads its
log.  The modules that must be refused are built at test time.  The cases
with the real module need build/lib/unit/modules/*.tls.so, from
"./configure openssl".
"""

import json
import os
import re
import shlex
import shutil
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

from unit import port as port_map
from unit.applications.tls import ApplicationTLS
from unit.http import HTTP1
from unit.option import option
from unit.utils import public_dir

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


def makefile_var(name):
    """The words of one variable of build/Makefile."""
    text = Path(f'{option.current_dir}/build/Makefile').read_text(
        encoding='utf-8'
    )
    match = re.search(rf'^{name}[ \t]*=(.*)$', text, re.M)

    assert match is not None, f'{name} in build/Makefile'

    return shlex.split(match.group(1).replace('$(EXTRA_CFLAGS)', ''))


class Unit:
    """A unitd with a modules directory of its own."""

    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix='unit-test-tls-module-')

        self.modules = f'{self.dir}/modules'
        self.log = f'{self.dir}/unit.log'
        self.control = f'{self.dir}/control.unit.sock'
        self.process = None

        for name in (self.modules, f'{self.dir}/state'):
            Path(name).mkdir()

        public_dir(self.dir)

    def cc(self, source, name='bad.tls.so'):
        """Build a module from C source with the flags of the build."""
        path = f'{self.dir}/{name}.c'
        Path(path).write_text(source, encoding='utf-8')

        flags = [f for f in makefile_var('CFLAGS') if f != '-Werror']
        result = subprocess.run(
            [
                *makefile_var('CC'),
                *flags,
                *makefile_var('NXT_INCS'),
                '-shared',
                '-fPIC',
                '-o',
                f'{self.modules}/{name}',
                path,
            ],
            check=False,
            capture_output=True,
            # The include paths of the build are relative to the source tree.
            cwd=option.current_dir,
        )

        assert result.returncode == 0, result.stderr.decode()

        public_dir(self.dir)

    def real_module(self):
        built = Path(f'{option.current_dir}/build/lib/unit/modules')
        modules = sorted(built.glob('*.tls.so'))

        if not modules:
            pytest.skip('no TLS module is built')

        shutil.copy(modules[0], self.modules)

        for module in built.glob('python*.unit.so'):
            shutil.copy(module, self.modules)

        public_dir(self.dir)

    def start(self, *options, env=None):
        args = [
            f'{option.current_dir}/build/sbin/unitd',
            '--no-daemon',
            '--modulesdir',
            self.modules,
            '--statedir',
            f'{self.dir}/state',
            '--pid',
            f'{self.dir}/unit.pid',
            '--log',
            self.log,
            '--control',
            f'unix:{self.control}',
            '--tmpdir',
            self.dir,
            *options,
        ]

        if option.user:
            args.extend(['--user', option.user])

        self.process = subprocess.Popen(
            args,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
            env=env,
        )

        # The controller listens after the router applied the stored
        # configuration, or refused it.
        for _ in range(150):
            if Path(self.control).exists():
                return

            time.sleep(0.1)

        pytest.fail(f'unitd did not start:\n{self.text()}')

    def stop(self):
        if self.process is None:
            return

        self.process.send_signal(signal.SIGTERM)

        try:
            self.process.wait(timeout=30)

        finally:
            try:
                os.killpg(self.process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass

            self.process = None

    def remove(self):
        self.stop()
        shutil.rmtree(self.dir, ignore_errors=True)

    def request(self, method, url, body=''):
        kwargs = {'url': url, 'sock_type': 'unix', 'addr': self.control}

        if method == 'put':
            kwargs['body'] = body

        return json.loads(getattr(HTTP1(), method)(**kwargs)['body'])

    def conf(self, conf):
        return self.request('put', '/config', json.dumps(conf))

    def text(self):
        if not Path(self.log).exists():
            return ''

        return Path(self.log).read_text(encoding='utf-8', errors='ignore')

    def processes(self):
        """The processes of this unitd: {pid: title}."""
        found = {}

        for stat in Path('/proc').glob('[0-9]*/stat'):
            try:
                fields = stat.read_text().rsplit(')', 1)[1].split()

                if int(fields[2]) != self.process.pid:
                    continue

                cmdline = stat.with_name('cmdline').read_bytes()

            except OSError:
                continue

            title = cmdline.rstrip(b'\0').decode(errors='replace')
            found[int(stat.parent.name)] = title

        return found


@pytest.fixture()
def unit():
    instance = Unit()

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
    unit.real_module()
    module = next(Path(unit.modules).glob('*.tls.so'))
    Path(f'{unit.modules}/other.tls.so').write_text('x', encoding='utf-8')

    unit.start('--tls-module', module.name[: -len('.tls.so')])

    resp = unit.request('put', '/certificates/default', certificate(unit))
    assert 'success' in resp, resp
    assert 'success' in unit.conf(with_tls()), 'TLS configuration'

    log = unit.text()
    assert re.search(rf'TLS module ".+/{module.name}" loaded', log), log
    assert 'other.tls.so' not in log, log


def test_tls_module_option_empty_environment(unit):
    """The process title takes the place of argv, and the name stays."""
    unit.real_module()
    module = next(Path(unit.modules).glob('*.tls.so'))

    unit.start('--tls-module', module.name[: -len('.tls.so')], env={})

    resp = unit.request('put', '/certificates/default', certificate(unit))
    assert 'success' in resp, resp
    assert 'success' in unit.conf(with_tls()), 'TLS configuration'


def test_tls_module_option_missing(unit):
    unit.real_module()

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

    unit.real_module()

    module = next(Path(unit.modules).glob('*.tls.so'))
    size = module.stat().st_size * percent // 100
    os.truncate(module, size)

    check_without_tls(
        unit, rf'\.tls\.so": the file is cut short: it has {size} bytes'
    )


def test_tls_module_undefined_symbol(unit):
    unit.cc(
        'extern void no_such_function(void);\n'
        'void (*nxt_tls_module)(void) = no_such_function;\n'
    )

    check_without_tls(unit, r'failed to load TLS module .+no_such_function')


def test_tls_module_no_table(unit):
    unit.cc('int  other_symbol = 1;\n')

    check_without_tls(unit, r'bad\.tls\.so": no "nxt_tls_module" symbol')


def test_tls_module_wrong_version(unit):
    # A table of another version can end right after "version".
    unit.cc(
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

    unit.real_module()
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

    unit.real_module()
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

    unit.real_module()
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
    unit.real_module()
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

    unit.real_module()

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
