"""A unitd with its own modules directory, for the tests of core modules."""

import json
import os
import re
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


def version():
    return subprocess.check_output(
        [f'{option.current_dir}/build/sbin/unitd', '--version'],
        stderr=subprocess.STDOUT,
    ).decode()


def makefile_var(name):
    """The words of one variable of build/Makefile."""
    text = Path(f'{option.current_dir}/build/Makefile').read_text(
        encoding='utf-8'
    )
    match = re.search(rf'^{name}[ \t]*=(.*)$', text, re.M)

    assert match is not None, f'{name} in build/Makefile'

    return shlex.split(match.group(1).replace('$(EXTRA_CFLAGS)', ''))


def module_cflags():
    """The flags of the libraries whose headers the headers of unitd
    include, such as njs: configure saves them for the protocol modules."""
    text = Path(f'{option.current_dir}/build/autoconf.data').read_text(
        encoding='utf-8'
    )
    match = re.search(r"^NXT_HTTP_PROTO_CFLAGS='(.*)'$", text, re.M)

    return shlex.split(match.group(1)) if match is not None else []


class Unit:
    """A unitd with a modules directory of its own."""

    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix='unit-test-module-')

        self.modules = f'{self.dir}/modules'
        self.log = f'{self.dir}/unit.log'
        self.control = f'{self.dir}/control.unit.sock'
        self.process = None

        for name in (self.modules, f'{self.dir}/state'):
            Path(name).mkdir()

        public_dir(self.dir)

    def cc(self, name, source):
        """Build a module from C source with the flags of the build."""
        path = f'{self.dir}/{name}.c'
        Path(path).write_text(source, encoding='utf-8')

        flags = [f for f in makefile_var('CFLAGS') if f != '-Werror']
        result = subprocess.run(
            [
                *makefile_var('CC'),
                *flags,
                *makefile_var('NXT_INCS'),
                *module_cflags(),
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

    def copy(self, pattern, limit=None):
        """Copy modules of the build.  Skip the test if "limit" is not met."""
        built = Path(f'{option.current_dir}/build/lib/unit/modules')
        modules = sorted(built.glob(pattern))

        if limit is not None and len(modules) < limit:
            pytest.skip(f'no {pattern} is built')

        for module in modules[:limit]:
            shutil.copy(module, self.modules)

        public_dir(self.dir)

    def copy_http1(self):
        """Without this module a --http1-module build has no listeners."""
        if '--http1-module' in version():
            self.copy('http1*.proto.so', 1)

    def start(self, *options):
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
        )

        # The main process creates the control socket before it starts the
        # other processes, so its file says little.  The controller accepts
        # a connection only after the router applied the stored
        # configuration, or refused it: after an answer the log and the
        # listeners are in that state.
        for _ in range(150):
            if Path(self.control).exists():
                self.request('get', '/config')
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
