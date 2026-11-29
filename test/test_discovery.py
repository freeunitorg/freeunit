"""The discovery process loads each language module in its own process.

In one process, a library that is not unloaded stays.  musl never unloads
one, and glibc keeps a library linked with "-z nodelete".  The next module
that needs a library of the same name then binds to that library, and its
relocation fails.  On Alpine Linux this broke a second PHP module.  Here two
copies of libdep.so, each linked with "-z nodelete", export different
functions.

A module whose code ends the process during dlopen() must also not take
the other modules with it.

The modules are built at test time with cc(1).  Each test starts its own
unitd with its own modules directory and reads its log.  No TCP port is
used.
"""

import os
import re
import resource
import shutil
import signal
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

from unit.option import option
from unit.utils import public_dir

LOADED = r'\[notice\].+module: python {} ".+/{}\.unit\.so"'
STARTED = r'controller started'


@pytest.fixture(scope='module')
def compiler():
    cc = shutil.which('cc') or shutil.which('gcc')

    if cc is None:
        pytest.skip('requires a C compiler')

    if not Path(f'{option.current_dir}/build/sbin/unitd').is_file():
        pytest.skip('could not find unitd')

    return cc


def build(cc, args):
    result = subprocess.run(
        [cc, '-shared', '-fPIC', '-O1', *args],
        check=False,
        capture_output=True,
    )

    assert result.returncode == 0, f'cc {args}:\n{result.stderr.decode()}'


class Discovery:
    """A unitd with a modules directory of its own."""

    def __init__(self, cc):
        self.cc = cc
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
        build(
            self.cc,
            [
                f'-DTEST_VERSION="{version}"',
                f'-I{option.current_dir}/src',
                f'-I{option.current_dir}/build/include',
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

    def start(self):
        def no_core():
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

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
            start_new_session=True,
            preexec_fn=no_core,
        )

        # main starts the controller only after the module list arrives.
        for _ in range(150):
            if re.search(STARTED, self.text()):
                break

            time.sleep(0.1)

        return self.text()

    def text(self):
        if not Path(self.log).exists():
            return ''

        return Path(self.log).read_text(encoding='utf-8', errors='ignore')

    def stop(self):
        if self.process is not None and self.process.poll() is None:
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

    assert re.search(STARTED, log), f'controller started:\n{log}'
    assert re.search(LOADED.format('90.1', 'a'), log), 'a is loaded'
    assert re.search(LOADED.format('90.2', 'b'), log), f'b is loaded:\n{log}'
    assert not re.search(r'\[alert\]', log), f'no alert:\n{log}'


def test_discovery_module_aborts(discovery):
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', '90.2', '-DTEST_ABORT')

    log = discovery.start()

    assert re.search(STARTED, log), f'controller started:\n{log}'
    assert re.search(LOADED.format('90.1', 'a'), log), f'a is loaded:\n{log}'
    assert re.search(
        r'\[alert\].+discovery child \d+ of module ".+/b\.unit\.so" '
        r'was killed by signal 6, the module is skipped',
        log,
    ), f'alert for b:\n{log}'


def test_discovery_module_exits(discovery):
    discovery.module_dep('a', '90.1', 'depa', 'dep_a')
    discovery.module('b', '90.2', '-DTEST_EXIT')

    log = discovery.start()

    assert re.search(STARTED, log), f'controller started:\n{log}'
    assert re.search(LOADED.format('90.1', 'a'), log), f'a is loaded:\n{log}'
    assert re.search(
        r'\[alert\].+discovery child \d+ of module ".+/b\.unit\.so" '
        r'exited with code 0 and sent 0 bytes that are not a module',
        log,
    ), f'alert for b:\n{log}'
