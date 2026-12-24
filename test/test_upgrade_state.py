"""A state directory that an earlier release wrote loads, and works as before.

An update replaces unitd and keeps the state directory.  What ran before the
update must run after it: a stored configuration that the new unitd refuses
leaves it with no configuration at all, and a route that answers in another
way is a change for the clients of every such configuration.

The fixtures in test/upgrade/ are state directories that released versions
wrote, with the answers those versions gave to a list of requests; see
test/unit/upgrade.py, and test/upgrade/generate.py, which writes them.  Each
test starts unitd on such a directory and compares.

A new release needs no new fixture to be checked against the old ones.  To
check later versions against it, run generate.py with its build.
"""

import json
import re
import shutil
import ssl
import subprocess
import tempfile
from pathlib import Path

import pytest

from conftest import unit_run, unit_stop
from unit import upgrade
from unit.applications.proto import ApplicationProto
from unit.option import option
from unit.status import Status
from unit.utils import public_dir

client = ApplicationProto()

# The modules that the configuration of a fixture needs.
FIXTURES = {
    'core': {},
    'addresses': {},
    'regex': {'regex': 'any'},
    'tls': {'openssl': 'any'},
    'python': {'python': 'any'},
}

# The control API of this version refuses a part of these configurations,
# which unitd still loads: see test_routes_source_malformed_stored.
NOT_UPDATED = ('addresses',)


# Answers that are not the answers of the release: the release, the fixture,
# the method and the URL of the probe, and the response headers that are not
# sent any more.  Any other difference fails the test, and so does an entry
# that the code no longer needs.
#
# CHANGED is for a difference that a later version decided on, and that its
# changes tell of.  It is empty.
CHANGED = {}

# UNDECIDED is for a difference that is known and that nobody decided on:
# a test that meets one is reported as XFAIL, with the reason below.  An
# entry goes away with a fix, or moves to CHANGED with a decision.
#
# Since 1.37.4 a request that a "share" hands to its "fallback" gets the
# "response_headers" of the fallback, whatever its method.  Before, a method
# other than GET and HEAD got the "response_headers" of the share instead.
# The security headers that such a configuration sets on the share are not
# on the answers of the application to POST any more; they never were on
# its answers to GET.  No entry of CHANGES tells of it.
UNDECIDED = {
    ('1.37.3', 'python', 'POST', '/static/hello.txt'): ['X-Route'],
    ('1.37.3', 'python', 'POST', '/no/such/file'): ['X-Route'],
}

UNDECIDED_REASON = (
    'known and not decided: the "response_headers" of a "share" are not '
    'added to what its "fallback" answers to a method other than GET and '
    'HEAD, as they were in 1.37.3'
)


def fixtures(skip=()):
    return [
        pytest.param((release, name), id=f'{release}-{name}')
        for release in upgrade.releases()
        for name in FIXTURES
        if name not in skip
    ]


def version_number():
    """What this unitd writes to the "version" file."""
    text = subprocess.check_output(
        [f'{option.current_dir}/build/sbin/unitd', '--version'],
        stderr=subprocess.STDOUT,
    ).decode()

    major, minor, patch = re.search(
        r'unit version: (\d+)\.(\d+)\.(\d+)', text
    ).groups()

    return f'{major}{int(minor):02}{int(patch):02}'


class Stored:
    """A copy of a fixture, and the unitd of the suite started on it."""

    def __init__(self, release, name):
        self.release = release
        self.name = name

        self.dir = tempfile.mkdtemp(prefix='unit-upgrade-')
        public_dir(self.dir)

        self.statedir = Path(self.dir, 'state')
        self.conf, self.probes = upgrade.install(
            release, name, self.dir, self.statedir
        )

        self.context = None
        self.undecided = False

        if name == 'tls':
            self.certificate()

    def certificate(self):
        """A bundle in the state directory, as the control API stores it."""
        key = f'{self.dir}/upgrade.key'
        crt = f'{self.dir}/upgrade.crt'

        subprocess.check_output(
            [
                'openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                '-subj', '/CN=localhost/', '-days', '2',
                '-keyout', key, '-out', crt,
            ],
            stderr=subprocess.STDOUT,
        )

        certs = self.statedir / 'certs'
        certs.mkdir(mode=0o700)

        bundle = certs / upgrade.CERTIFICATE
        bundle.write_bytes(Path(crt).read_bytes() + Path(key).read_bytes())
        bundle.chmod(0o600)

        self.context = ssl.create_default_context()
        self.context.check_hostname = False
        self.context.verify_mode = ssl.CERT_NONE

    def start(self):
        unit_stop()
        unit_run(state_dir=str(self.statedir))

    def expected(self, probe):
        """The answer of the release, but for the entries of CHANGED and of
        UNDECIDED."""

        request = probe['request']
        answer = probe['answer']

        key = (
            self.release,
            self.name,
            request.get('method', 'GET'),
            request['url'],
        )

        dropped = CHANGED.get(key)

        if dropped is None:
            dropped = UNDECIDED.get(key)

            if dropped is None:
                return answer

            self.undecided = True

        assert all(name in answer['headers'] for name in dropped), (
            f'a header that the release did not send is named for {request}'
        )

        headers = {
            name: value
            for name, value in answer['headers'].items()
            if name not in dropped
        }

        return {**answer, 'headers': headers}

    def check(self):
        """The stored configuration is loaded and answers as recorded."""
        assert client.conf_get() == self.conf, 'stored configuration loaded'

        different = []

        for probe in self.probes:
            got = upgrade.ask(client, probe['request'], self.context)

            if got != self.expected(probe):
                different.append(
                    {
                        'request': probe['request'],
                        'before': probe['answer'],
                        'now': got,
                    }
                )

        assert not different, (
            f'{len(different)} of {len(self.probes)} answers differ from '
            f'{self.release}:\n{json.dumps(different, indent=1)}'
        )

    def report(self):
        """Ends a test that has passed but for a difference of UNDECIDED."""
        if self.undecided:
            pytest.xfail(UNDECIDED_REASON)


@pytest.fixture
def stored(requires_restart, require, monkeypatch, request):
    release, name = request.param

    if FIXTURES[name]:
        require({'modules': FIXTURES[name]})

    # unit_run() checks that /status of a new unitd lists no application.
    monkeypatch.setattr(Status, '_check_zeros', lambda: None)

    instance = Stored(release, name)

    yield instance

    unit_stop()
    shutil.rmtree(instance.dir, ignore_errors=True)


@pytest.mark.parametrize('stored', fixtures(), indirect=True)
def test_upgrade_state_loads(stored):
    stored.start()
    stored.check()
    stored.report()


@pytest.mark.parametrize('stored', fixtures(skip=NOT_UPDATED), indirect=True)
def test_upgrade_state_updates(stored):
    """The control API validates the whole configuration at each change, so
    a value that it no longer takes would make every update fail."""

    stored.start()

    settings = stored.conf.setdefault('settings', {})
    settings.setdefault('http', {})['idle_timeout'] = 75

    assert 'success' in client.conf(
        settings, 'settings'
    ), 'an update of the stored configuration'

    # The answer waits for the store.
    assert (
        json.loads((stored.statedir / 'conf.json').read_bytes()) == stored.conf
    ), 'stored again'
    assert (
        stored.statedir / 'version'
    ).read_text() == version_number(), 'with the version of this unitd'

    # What this version stored is loaded, too.
    stored.start()
    stored.check()
    stored.report()


def test_upgrade_state_fixtures():
    """Each fixture is complete, and none has a secret or a path of the
    machine that wrote it."""

    assert upgrade.releases(), 'fixtures'

    for release in upgrade.releases():
        for name in FIXTURES:
            fixture = upgrade.FIXTURES / release / name

            assert sorted(p.name for p in fixture.iterdir()) == [
                'conf.json',
                'probes.json',
                'version',
            ], f'{release}/{name}: no other file, so no stored certificate'

            major, minor, patch = (int(n) for n in release.split('.'))
            assert (fixture / 'version').read_text() == (
                f'{major}{minor:02}{patch:02}'
            ), f'{release}/{name}: the version file of the release'

            conf = (fixture / 'conf.json').read_text(encoding='utf-8')
            probes = (fixture / 'probes.json').read_text(encoding='utf-8')

            json.loads(conf)
            assert json.loads(probes), f'{release}/{name}: probes'

            for text in (conf, probes):
                assert 'PRIVATE KEY' not in text, f'{release}/{name}: key'

                # Every path starts at the placeholder.
                paths = text.replace(f'{upgrade.PLACEHOLDER}/', '')
                paths = paths.replace(f'"{upgrade.PLACEHOLDER}"', '')

                for prefix in ('/tmp', '/home', '/root', '/var', '/usr'):
                    assert f'{prefix}/' not in paths, (
                        f'{release}/{name}: a path below {prefix}'
                    )
