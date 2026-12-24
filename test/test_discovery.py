"""The discovery process loads each language module in its own process.

In one process, a library that is not unloaded stays.  musl never unloads
one, and glibc keeps a library linked with "-z nodelete".  The next module
that needs a library of the same name then binds to that library, and its
relocation fails.  On Alpine Linux this broke a second PHP module.  Here two
copies of libdep.so, each linked with "-z nodelete", export different
functions.

A module whose code ends the process during dlopen() must also not take
the other modules with it.

The modules are built at test time with the compiler and the flags of the
build, from build/Makefile.  Each test starts its own unitd with its own
modules directory and reads its log.  No TCP port is used.
"""

import json
import os
import re
import resource
import shlex
import shutil
import signal
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

from unit.http import HTTP1
from unit.option import option
from unit.utils import public_dir

LOADED = r'\[notice\].+module: python {} ".+/{}\.unit\.so"'
STARTED = r'router started'


def makefile_var(text, name):
    """The words of one variable of build/Makefile."""
    match = re.search(rf'^{name}[ \t]*=(.*)$', text, re.M)

    if match is None:
        pytest.skip(f'could not find {name} in build/Makefile')

    return shlex.split(match.group(1).replace('$(EXTRA_CFLAGS)', ''))


@pytest.fixture(scope='module')
def compiler():
    """The compiler and the flags that ./configure gave to the modules.

    A module includes nxt_main.h.  So it needs the include paths of
    --cc-opt (an njs that is not in /usr/include), and it must have the ABI
    of unitd (-m32, a sanitizer).  The rule of a language module in
    build/Makefile is "$(CC) -c $(CFLAGS) $(NXT_INCS)", and these are the
    same words.  -Werror is dropped: a new compiler warning must not fail
    this test.
    """
    # The modules and libdep.so are linked with ELF options (-soname,
    # -z nodelete); the linkers of macOS and Solaris do not take them.
    if option.system != 'Linux':
        pytest.skip('the test modules are linked for ELF on Linux only')

    makefile = Path(f'{option.current_dir}/build/Makefile')

    if not makefile.is_file():
        pytest.skip('could not find build/Makefile')

    if not Path(f'{option.current_dir}/build/sbin/unitd').is_file():
        pytest.skip('could not find unitd')

    text = makefile.read_text(encoding='utf-8')
    cc = makefile_var(text, 'CC')

    if not cc or shutil.which(cc[0]) is None:
        pytest.skip('requires the C compiler of the build')

    cflags = [f for f in makefile_var(text, 'CFLAGS') if f != '-Werror']

    return {
        'cc': cc,
        'module': cflags + makefile_var(text, 'NXT_INCS'),
        'sanitize': any(f.startswith('-fsanitize') for f in cflags),
    }


def build(cc, args):
    # The include paths of the build are relative to the source tree.
    result = subprocess.run(
        [*cc, '-shared', '-fPIC', *args],
        check=False,
        capture_output=True,
        cwd=option.current_dir,
    )

    assert result.returncode == 0, f'cc {args}:\n{result.stderr.decode()}'


class Discovery:
    """A unitd with a modules directory of its own."""

    def __init__(self, compiler):
        self.cc = compiler['cc']
        self.cflags = compiler['module']
        self.dir = tempfile.mkdtemp(prefix='unit-test-discovery-')
        public_dir(self.dir)

        self.modules = f'{self.dir}/modules'
        self.log = f'{self.dir}/unit.log'
        self.process = None

        Path(self.modules).mkdir()
        Path(f'{self.dir}/state').mkdir()

    def dep(self, sub, func):
        """Build <sub>/libdep.so that exports func(), with -z nodelete."""
        out = f'{self.dir}/{sub}'
        Path(out).mkdir()

        build(
            self.cc,
            [
                *self.cflags,
                f'-DTEST_DEP={func}',
                '-Wl,-soname,libdep.so',
                '-Wl,-z,nodelete',
                '-o',
                f'{out}/libdep.so',
                f'{option.test_dir}/discovery_dep.c',
            ],
        )

        return out

    def module(self, name, version, *args):
        # The version goes in a header: a long one does not fit in one
        # command line argument.
        header = f'{self.dir}/{name}-version.h'
        Path(header).write_text(f'#define TEST_VERSION "{version}"\n')

        build(
            self.cc,
            [
                *self.cflags,
                '-include',
                header,
                '-o',
                f'{self.modules}/{name}.unit.so',
                f'{option.test_dir}/discovery_module.c',
                *args,
            ],
        )

    def module_dep(self, name, version, sub, func):
        out = self.dep(sub, func)

        self.module(
            name,
            version,
            f'-DTEST_DEP={func}',
            f'-L{out}',
            f'-Wl,-rpath,{out}',
            '-ldep',
        )

    def start(self, env=None, sigchld=signal.SIG_DFL):
        def preexec():
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
            signal.signal(signal.SIGCHLD, sigchld)

        self.process = subprocess.Popen(
            [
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
                f'unix:{self.dir}/control.unit.sock',
                '--tmpdir',
                self.dir,
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=None if env is None else {**os.environ, **env},
            start_new_session=True,
            preexec_fn=preexec,
        )

        # main starts the controller and the router only after the module
        # list arrives.  /status needs the router.
        for _ in range(150):
            if re.search(STARTED, self.text()):
                break

            time.sleep(0.1)

        return self.text()

    def versions(self):
        """The python versions that the main process registered.

        The "module:" line in the log comes from the discovery child.  Only
        /status shows what the main process received.
        """
        resp = HTTP1().get(
            url='/status/modules',
            sock_type='unix',
            addr=f'{self.dir}/control.unit.sock',
        )

        assert resp['status'] == 200, resp['body']

        modules = json.loads(resp['body']).get('python', [])

        if isinstance(modules, dict):
            modules = [modules]

        return sorted(module['version'] for module in modules)

    def text(self):
        if not Path(self.log).exists():
            return ''

        return Path(self.log).read_text(encoding='utf-8', errors='ignore')

    def stop(self):
        if self.process is not None:
            # Kill the group even when main is gone: a discovery child that
            # hangs can outlive it.
            try:
                os.killpg(self.process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass

            self.process.wait(timeout=30)

        shutil.rmtree(self.dir, ignore_errors=True)


@pytest.fixture()
def discovery(compiler):
    instance = Discovery(compiler)

    yield instance

    instance.stop()


def test_discovery_same_library_name(discovery):
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module_dep('b', '90.2', 'depb', 'dep_b')

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log}'
    assert re.search(LOADED.format('90.1', 'a'), log), 'a is loaded'
    assert re.search(LOADED.format('90.2', 'b'), log), f'b is loaded:\n{log}'
    assert not re.search(r'\[alert\]', log), f'no alert:\n{log}'
    assert discovery.versions() == ['90.1', '90.2'], 'main has both'

    # discovery reaps its children itself: their SIGCHLD is not news.
    log = discovery.text()
    assert not re.search(r'SIGCHLD\) received, ignored', log), log


def test_discovery_sigchld_ignored(discovery):
    # exec() keeps an ignored SIGCHLD of the parent.  The kernel then reaps
    # the children, and waitpid() returns ECHILD.
    discovery.module('a', '90.1')

    log = discovery.start(sigchld=signal.SIG_IGN)

    assert re.search(STARTED, log), f'router started:\n{log}'
    assert not re.search(r'\[alert\]', log), f'no alert:\n{log}'
    assert discovery.versions() == ['90.1'], 'main has a'

    # Applications inherit the action of main.
    status = Path(f'/proc/{discovery.process.pid}/status').read_text()
    ignored = int(re.search(r'SigIgn:\s*(\w+)', status).group(1), 16)
    assert not ignored & (1 << (signal.SIGCHLD - 1)), 'default action'

    # Main ends its exit when it gets the SIGCHLD of its last child.
    discovery.process.send_signal(signal.SIGTERM)
    assert discovery.process.wait(timeout=15) == 0, 'main exits'


def test_discovery_same_version(discovery):
    discovery.module('a', '90.1')
    discovery.module('b', '90.1')

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log}'
    assert re.search(
        r'\[notice\].+ignoring .+/b\.unit\.so module with the same '
        r'application language version python 90\.1 as in .+/a\.unit\.so',
        log,
    ), f'b is ignored:\n{log}'
    assert not re.search(r'\[alert\]', log), f'no alert:\n{log}'
    assert discovery.versions() == ['90.1'], 'main has a only'


def test_discovery_not_a_library(discovery):
    discovery.module('a', '90.1')
    Path(f'{discovery.modules}/b.unit.so').write_text('not a library')

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log}'
    assert re.search(r'\[alert\].+dlopen\(".+/b\.unit\.so"\)', log), log
    assert not re.search(r'discovery child', log), f'child alert only:\n{log}'
    assert discovery.versions() == ['90.1'], 'main has a only'


def test_discovery_module_aborts(discovery):
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', '90.2', '-DTEST_ABORT')

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log}'
    assert re.search(LOADED.format('90.1', 'a'), log), f'a is loaded:\n{log}'
    assert re.search(
        r'\[alert\].+discovery child \d+ of module ".+/b\.unit\.so" '
        r'was killed by signal 6, the module is skipped',
        log,
    ), f'alert for b:\n{log}'
    assert discovery.versions() == ['90.1'], 'main has a only'


def test_discovery_module_exits(discovery):
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', '90.2', '-DTEST_EXIT=0')

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log}'
    assert re.search(LOADED.format('90.1', 'a'), log), f'a is loaded:\n{log}'
    assert re.search(
        r'\[alert\].+discovery child \d+ of module ".+/b\.unit\.so" '
        r'exited with code 0 and sent 0 bytes that are not a module',
        log,
    ), f'alert for b:\n{log}'
    assert discovery.versions() == ['90.1'], 'main has a only'


def test_discovery_module_exits_code(discovery):
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', '90.2', '-DTEST_EXIT=2')

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log}'
    assert re.search(LOADED.format('90.1', 'a'), log), f'a is loaded:\n{log}'
    assert re.search(
        r'\[alert\].+discovery child \d+ of module ".+/b\.unit\.so" '
        r'exited with code 2, the module is skipped',
        log,
    ), f'alert for b:\n{log}'
    assert discovery.versions() == ['90.1'], 'main has a only'


def test_discovery_large_record(discovery):
    # The text of b is larger than a pipe (64 KiB on Linux).  The parent
    # reads it while the child writes.
    version = '90.' + '2' * (100 * 1024)

    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', version)

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log[-4096:]}'
    assert not re.search(r'\[alert\]', log), f'no alert:\n{log[-4096:]}'
    assert discovery.versions() == ['90.1', version], 'main has both'


def test_discovery_too_large_record(discovery):
    # What is left after the limit is larger than a pipe (64 KiB on Linux).
    # The child waits to write it, so the parent must stop the child.
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', '90.' + '2' * (400 * 1024))

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log[-4096:]}'
    assert re.search(
        r'\[alert\].+discovery child \d+ of module ".+/b\.unit\.so" '
        r'sent more than 262144 bytes, the module is skipped',
        log,
    ), f'alert for b:\n{log[-4096:]}'
    assert discovery.versions() == ['90.1'], 'main has a only'


def record_version(discovery, size):
    """A version that makes the text of module b exactly "size" bytes.

    The text is [{"type":...,"name":"python","version":"<v>","file":"<f>",
    "mounts":[]}]: 63 bytes and the version and the file name.
    """
    length = size - 63 - len(f'{discovery.modules}/b.unit.so')

    return '90.' + '2' * (length - 3)


def test_discovery_record_at_limit(discovery):
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', record_version(discovery, 256 * 1024))

    log = discovery.start()

    # The parent logs every module that it skips.  /status is not read
    # here: its text with this version is larger than the controller sends
    # in full.
    assert re.search(STARTED, log), f'router started:\n{log[-4096:]}'
    assert not re.search(r'\[alert\]', log), f'no alert:\n{log[-4096:]}'
    assert not re.search(r'skipped', log), f'b is kept:\n{log[-4096:]}'


def test_discovery_record_over_limit(discovery):
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', record_version(discovery, 256 * 1024 + 1))

    log = discovery.start()

    assert re.search(STARTED, log), f'router started:\n{log[-4096:]}'
    assert re.search(
        r'\[alert\].+discovery child \d+ of module ".+/b\.unit\.so" '
        r'sent more than 262144 bytes, the module is skipped',
        log,
    ), f'alert for b:\n{log[-4096:]}'
    assert discovery.versions() == ['90.1'], 'main has a only'


@pytest.fixture()
def fail_lib(discovery, compiler):
    """An LD_PRELOAD library that fails one call in the discovery process.

    With a sanitizer, the runtime must come first in the list of loaded
    libraries, and a sanitizer intercepts fork() itself.
    """
    if compiler['sanitize']:
        pytest.skip('LD_PRELOAD is not used with a sanitizer build')

    lib = f'{discovery.dir}/discovery_fail.so'

    build(
        discovery.cc,
        [
            '-o',
            lib,
            f'{option.test_dir}/discovery_fail.c',
            '-ldl',
        ],
    )

    return lib


@pytest.mark.parametrize(
    'func, alert',
    [
        (
            'pipe2',
            r'pipe2\(\) failed .+\n.+module ".+/a\.unit\.so" is skipped',
        ),
        ('fork', r'fork\(\) failed .+, module ".+/a\.unit\.so" is skipped'),
        (
            'waitpid',
            r'waitpid\(\d+\) failed .+, module ".+/a\.unit\.so" is skipped',
        ),
    ],
    ids=['pipe2', 'fork', 'waitpid'],
)
def test_discovery_call_fails(discovery, fail_lib, func, alert):
    # The first module file in glob order is a: its call fails, and b
    # still loads.
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module_dep('b', '90.2', 'depb', 'dep_b')

    log = discovery.start(
        env={'LD_PRELOAD': fail_lib, 'TEST_DISCOVERY_FAIL': func}
    )

    assert re.search(STARTED, log), f'router started:\n{log}'
    assert re.search(r'\[alert\].+' + alert, log), f'alert for a:\n{log}'
    assert re.search(LOADED.format('90.2', 'b'), log), f'b is loaded:\n{log}'
    assert discovery.versions() == ['90.2'], 'main has b only'
