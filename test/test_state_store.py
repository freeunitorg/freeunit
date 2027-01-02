"""Persistence of the state directory (issue #215).

The controller hands each accepted configuration to the main process, which
writes it to <statedir>/conf.json.  That write used to go straight into
conf.json with O_TRUNC, so a store that could not finish left the file
truncated -- and the short-write path unlinked it outright, which is what
this test observes on the unfixed code: a configuration too large for the
filesystem leaves no conf.json at all.

The failure is arranged by putting the state directory on a 64 KiB tmpfs,
which needs root and CAP_SYS_ADMIN (pytest as root in a --privileged
container) as well as --restart; the test skips otherwise.  A store that
fails is answered with 500, and the configuration before it stays the one
that a restart loads.

Main runs each store in a short-lived child process, one at a time, and waits
for it before it exits (https://github.com/freeunitorg/freeunit/issues/516).
The controller answers a PUT only after that child has written and flushed
the file, so a 200 means that the configuration is on the disk.  The other
tests here check that a configuration answered with 200 is on disk after an
immediate SIGTERM, and that stores in quick succession leave the last
configuration.  They need --restart only.

The version tests seed a state directory by hand.  unitd writes the version
file with no line end, but a file written by hand often has one.
"""

import json
import os
import re
import shutil
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

import pytest

from conftest import unit_run, unit_stop
from unit.applications.proto import ApplicationProto
from unit.applications.tls import ApplicationTLS
from unit.log import Log
from unit.option import option
from unit.status import Status
from unit import port as port_map
from unit.utils import waitforsocket

client = ApplicationProto()
client_tls = ApplicationTLS()


SMALL_CONF = {
    "listeners": {"*:8080": {"pass": "routes"}},
    "routes": [{"action": {"return": 200}}],
}


def big_conf(routes):
    """Far more than the 64 KiB the filesystem below has."""

    return {
        "listeners": {"*:8080": {"pass": "routes"}},
        "routes": [
            {"match": {"uri": f"/{'p' * 200}{i}"}, "action": {"return": 200}}
            for i in range(routes)
        ],
    }


def wait_for_stored(statedir, expected, wait=100):
    """The configuration in <statedir>/conf.json, when its listeners match
    "expected".

    The controller answers a PUT only after the store child of main has
    written and flushed that file, so the first look finds it.  The retries
    are a guard against a slower machine, not a part of the contract."""

    conf_json = statedir / 'conf.json'

    for _ in range(wait):
        try:
            conf = json.loads(conf_json.read_text(encoding='utf-8'))
            if conf.get('listeners') == expected['listeners']:
                return conf
        except (OSError, ValueError):
            pass

        time.sleep(0.1)

    return None


def test_state_store_full_filesystem(requires_restart, skip_alert):
    """A store that runs out of space must not damage the stored config."""

    if os.geteuid() != 0:
        pytest.skip('requires root to mount a tmpfs')

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    mounted = subprocess.run(
        ['mount', '-t', 'tmpfs', '-o', 'size=64k', 'none', str(statedir)],
        check=False,
        capture_output=True,
    )

    if mounted.returncode != 0:
        pytest.skip(f'could not mount a tmpfs: {mounted.stderr.decode()}')

    # The two alerts of the failed store, and the alert of main about it.
    skip_alert(
        r'failed to store current configuration',
        r'write\(.*conf\.json\.tmp',
        r'state store child \d+ failed',
    )

    try:
        # main creates and writes everything here as root, so this only has
        # to be traversable.  0777 would be the very condition the store is
        # hardened against -- a state directory another user can plant a
        # symbolic link in.
        os.chmod(statedir, 0o755)

        unit_run(state_dir=str(statedir))

        # The configuration that must survive.
        assert 'success' in client.conf(SMALL_CONF), 'the small store'
        assert wait_for_stored(
            statedir, port_map.expected(SMALL_CONF)
        ) is not None, 'stored'

        stored = (statedir / 'conf.json').read_bytes()

        # The configuration is too large for the filesystem, so the store
        # child fails.  The answer waits for that child and refuses.
        assert 'error' in client.conf(big_conf(400)), 'the large PUT'

        # The store child logs the first alert, and main logs the second
        # when it reaps the child.
        assert Log.wait_for_record(
            r'failed to store current configuration'
        ), 'the store child failed'
        assert Log.wait_for_record(
            r'state store child \d+ failed'
        ), 'main logged the failed store'

        # The store failed; the previously stored configuration is intact,
        # byte for byte, and still parses.
        after = (statedir / 'conf.json').read_bytes()

        assert after == stored, (
            'conf.json was damaged by a store that could not complete'
        )
        assert json.loads(after)['listeners'] == port_map.expected(
            SMALL_CONF['listeners']
        )

        # And nothing was left half-written next to it.
        assert [p.name for p in statedir.iterdir() if '.tmp' in p.name] == []

        # "version" is written in the same way beside conf.json, so a
        # store that damaged it would leave the state directory unloadable
        # even with conf.json intact.
        version = statedir / 'version'

        assert version.is_file(), 'version survived the failed store'
        assert version.read_bytes().strip() != b'', 'version is not empty'

    finally:
        unit_stop()
        subprocess.run(
            ['umount', str(statedir)], check=False, capture_output=True
        )
        # A failed umount would make rmdir() raise out of the finally and
        # mask whichever assertion above actually failed.
        shutil.rmtree(statedir, ignore_errors=True)


def test_state_store_failed_certificate(requires_restart, require, skip_alert):
    """After a failed store the disk still has the configuration before it.
    A certificate that only that configuration names must stay, or the next
    start refuses the configuration."""

    require({'modules': {'openssl': 'any'}})

    if os.geteuid() != 0:
        pytest.skip('requires root to mount a tmpfs')

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    mounted = subprocess.run(
        ['mount', '-t', 'tmpfs', '-o', 'size=64k', 'none', str(statedir)],
        check=False,
        capture_output=True,
    )

    if mounted.returncode != 0:
        shutil.rmtree(statedir, ignore_errors=True)
        pytest.skip(f'could not mount a tmpfs: {mounted.stderr.decode()}')

    skip_alert(
        r'failed to store current configuration',
        r'write\(.*conf\.json\.tmp',
        r'state store child \d+ failed',
    )

    tls_conf = {
        "listeners": {
            "*:8080": {"pass": "routes", "tls": {"certificate": "default"}}
        },
        "routes": [{"action": {"return": 200}}],
    }

    def delete_cert():
        return client_tls.conf_delete('/certificates/default')

    try:
        os.chmod(statedir, 0o755)

        unit_run(state_dir=str(statedir))

        client_tls.certificate()
        assert 'success' in client_tls.conf(tls_conf), 'the TLS store'

        # Each configuration runs, but none reaches the disk.
        for routes in (400, 401):
            assert 'error' in client_tls.conf(big_conf(routes)), 'large PUT'
            assert 'error' in delete_cert(), 'the disk names the certificate'

        unit_stop()
        unit_run(state_dir=str(statedir))

        assert client_tls.get_ssl()['status'] == 200, 'loaded on restart'

        # A store that succeeds releases the certificate.
        assert 'error' in client_tls.conf(big_conf(400)), 'large PUT again'
        assert 'success' in client_tls.conf(SMALL_CONF), 'the small store'
        assert 'success' in delete_cert(), 'nothing names the certificate'

    finally:
        unit_stop()
        subprocess.run(
            ['umount', str(statedir)], check=False, capture_output=True
        )
        shutil.rmtree(statedir, ignore_errors=True)


def test_state_store_failed_start_certificate(
    requires_restart, require, skip_alert
):
    """When a start cannot apply the stored configuration, unitd runs with an
    empty one.  The certificate that the stored one names must stay."""

    require({'modules': {'openssl': 'any'}})

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    skip_alert(
        r'bind\(.*failed',
        r'failed to apply (new conf|previous configuration)',
    )

    def delete_cert():
        return client_tls.conf_delete('/certificates/default')

    try:
        unit_run(state_dir=str(statedir))

        client_tls.certificate()
        assert 'success' in client_tls.conf(
            {
                "listeners": {
                    "*:8080": {
                        "pass": "routes",
                        "tls": {"certificate": "default"},
                    }
                },
                "routes": [{"action": {"return": 200}}],
            }
        ), 'the TLS store'

        unit_stop()

        with socket.socket() as busy:
            busy.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            busy.bind(('0.0.0.0', port_map.port(8080)))
            busy.listen(1)

            unit_run(state_dir=str(statedir))

            assert client_tls.conf_get('listeners') == {}, 'the port is busy'
            assert 'error' in delete_cert(), 'the disk names the certificate'

        unit_stop()
        unit_run(state_dir=str(statedir))

        assert client_tls.get_ssl()['status'] == 200, 'loaded on restart'

        assert 'success' in client_tls.conf(SMALL_CONF), 'a new store'
        assert 'success' in delete_cert(), 'nothing names the certificate'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def numbered_conf(i):
    """SMALL_CONF, made different per store by a setting."""

    return {
        "settings": {"http": {"header_read_timeout": 30 + i}},
        **SMALL_CONF,
    }


def stored_timeout(statedir):
    """The setting in conf.json, or None when there is no conf.json."""

    try:
        text = (statedir / 'conf.json').read_text(encoding='utf-8')
    except FileNotFoundError:
        return None

    return json.loads(text)['settings']['http']['header_read_timeout']


def group_alive(pgid):
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False

    return True


def put_and_terminate(statedir, count):
    """Start unitd on "statedir", PUT "count" configurations, and send
    SIGTERM to main as soon as the last one is answered.  Return the
    temporary directory of that unitd once main has exited."""

    unit = unit_run(state_dir=str(statedir))
    temp_dir = unit['temp_dir']

    for i in range(count):
        assert 'success' in client.conf(numbered_conf(i)), f'PUT {i}'

    os.kill(int(unit['pid']), signal.SIGTERM)

    assert unit['process'].wait(15) == 0, 'main exited with 0'

    # Main exits only after its store child: no process of its group is
    # left to finish the store.  In a container main is PID 1, and anything
    # left would be killed with it.
    assert not group_alive(unit['pgid']), 'no store child outlives main'

    log = Path(temp_dir, 'unit.log').read_text(encoding='utf-8')

    unit_stop()

    # The teardown checks only the log of the last unitd; check this one.
    Log.check_alerts(log=log)

    return temp_dir


def restart_and_get_timeout(statedir):
    unit_run(state_dir=str(statedir))

    return client.conf_get('settings/http/header_read_timeout')


@pytest.mark.parametrize('count', [1, 4])
def test_state_store_at_exit(requires_restart, count):
    """A configuration answered with 200 is stored when SIGTERM follows the
    last answer: the only one, or the last of four.  No store child outlives
    main.

    Every answer waits for its store, so no store waits in line here.  The
    C test nxt_main_store_test() covers a store that waits behind another,
    and the SIGKILL of a store child at exit."""

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    expected = 30 + count - 1

    try:
        temp_dir = put_and_terminate(statedir, count)

        stored = stored_timeout(statedir)
        loaded = restart_and_get_timeout(statedir)

        shutil.rmtree(temp_dir, ignore_errors=True)

        assert stored == expected, 'the last store won'
        assert loaded == expected, 'loaded on restart'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def test_state_store_serialised(requires_restart):
    """Stores in quick succession run one after another and leave the last
    configuration, with no temporary file and no alert."""

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    try:
        unit_run(state_dir=str(statedir))

        for i in range(6):
            assert 'success' in client.conf(numbered_conf(i)), f'PUT {i}'

        last = numbered_conf(5)

        for _ in range(100):
            try:
                if stored_timeout(statedir) == 35:
                    break
            except (ValueError, KeyError):
                pass

            time.sleep(0.1)

        # A --debug build logs the start of each store child.  A store
        # child must not start before the previous one exits.
        running = None

        events = re.findall(
            r'#\d+ state store child (\d+)$|process (\d+) exited',
            Log.read(),
            re.M,
        )

        for start, exited in events:
            if start:
                assert running is None, f'child {start} ran with {running}'
                running = start

            elif exited == running:
                running = None

        assert stored_timeout(statedir) == 35, 'the last store won'

        # A store that ran after the last one would overwrite it; give any
        # such store the time to finish before the second look.
        time.sleep(1)

        conf = json.loads((statedir / 'conf.json').read_text(encoding='utf-8'))

        assert conf == port_map.expected(last), 'conf.json is the last conf'
        assert [p.name for p in statedir.iterdir() if '.tmp' in p.name] == []

        # Two stores that run at the same time race on the temporary name,
        # and one of them logs a failed rename() or a failed store.
        alerts = re.findall(r'.+\[alert\].+', Log.read())

        assert alerts == [], 'no alert'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


VERSION_CONF = {
    "listeners": {"*:8080": {"pass": "routes"}},
    "routes": [{"action": {"return": 204}}],
}


def run_with_version(version):
    """Start unitd on a state directory with this version file."""

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    (statedir / 'conf.json').write_text(
        json.dumps(port_map.expected(VERSION_CONF))
    )
    (statedir / 'version').write_bytes(version)

    unit_run(state_dir=str(statedir))

    return statedir


@pytest.mark.parametrize(
    'version',
    [b'13700\n', b'13700\r\n', b'13700 \t\n'],
    ids=['lf', 'crlf', 'ws'],
)
def test_state_store_version_line_end(requires_restart, version):
    """A line end after the number does not drop the stored configuration."""

    statedir = run_with_version(version)

    try:
        assert (
            client.conf_get('listeners')
            == port_map.expected(VERSION_CONF)['listeners']
        ), 'stored configuration loaded'

        # GET /config can answer before the router has bound the listener.
        waitforsocket(port_map.port(8080))

        assert client.get()['status'] == 204, 'stored configuration runs'
        assert not Log.findall(r'invalid version string'), 'no alert'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


@pytest.mark.parametrize(
    'version',
    [b'13700x\n', b'', b'\n', b' 13700', b'137\n00'],
    ids=['suffix', 'empty', 'blank', 'leading', 'inner'],
)
def test_state_store_version_invalid(requires_restart, skip_alert, version):
    """Other content is still an error, and nothing is restored."""

    skip_alert(r'failed to restore previous configuration')

    statedir = run_with_version(version)

    try:
        assert Log.wait_for_record(
            r'failed to restore previous configuration: '
            r'invalid version string'
        ), 'alert'
        assert client.conf_get('listeners') == {}, 'nothing restored'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


@pytest.mark.parametrize('reason', ['json', 'invalid', 'version', 'bind'])
def test_state_store_refused_logged(requires_restart, skip_alert, reason):
    """The log says that unitd runs an empty configuration, and that the
    refused file is kept before a change replaces it."""

    if reason == 'bind':
        try:
            with open('/proc/sys/net/ipv4/ip_nonlocal_bind') as f:
                if f.read().strip() != '0':
                    pytest.skip('ip_nonlocal_bind lets 192.0.2.1 be bound')
        except OSError:
            pass

    skip_alert(
        r'failed to restore previous configuration',
        r'the previous configuration is invalid',
        r'failed to apply previous configuration',
        r'failed to apply new conf',
        r'bind\(.+\) failed',
    )

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    conf_json = statedir / 'conf.json'
    content = {
        'json': '{"listeners": {"*:8080": {"pass": "rou',
        'invalid': '{"listeners": {"*:8080": {"pass": "blah"}}}',
        'version': '{"listeners": {}}',
        # An address for documentation (RFC 5737): bind() fails.
        'bind': '{"listeners": {"192.0.2.1:8080": {"pass": "routes"}}, '
        '"routes": []}',
    }[reason]

    kept = (
        r'\[warn\] \S+ ".+conf\.json" is kept as ".+conf\.json\.rejected" '
        r'before a change replaces it'
    )

    try:
        conf_json.write_text(content)

        if reason == 'version':
            (statedir / 'version').write_text('13700x')

        unit_run(state_dir=str(statedir))

        assert Log.wait_for_record(
            r'\[warn\].+unitd runs with an empty configuration, because the '
            r'stored one was not applied, .+; ".+conf\.json" is .+ kept as '
            r'".+conf\.json\.rejected"'
        ), 'the log says what runs'
        assert conf_json.read_text() == content, 'the start keeps the file'
        assert not Log.findall(kept), 'nothing kept yet'

        assert 'success' in client.conf('[]', 'routes'), 'change'
        assert Log.wait_for_record(kept), 'the log says so'

        assert 'success' in client.conf('[]', 'routes'), 'second change'
        assert len(Log.findall(kept)) == 1, 'said once'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


@pytest.mark.parametrize('reason', ['json', 'invalid', 'unreadable'])
@pytest.mark.parametrize(
    'module, path', [('openssl', 'certificates'), ('njs', 'js_modules')]
)
def test_state_store_refused_keeps_file(
    requires_restart, skip_alert, module, path, reason
):
    """A refused conf.json may name a certificate or a JS module, so a
    DELETE keeps it until a change of the configuration replaces the file."""

    if not option.available['modules'].get(module):
        pytest.skip(f'requires {module}')

    skip_alert(
        r'failed to restore previous configuration',
        r'the previous configuration is invalid',
        r'cannot read ',
    )

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    conf_json = statedir / 'conf.json'
    listener = {'pass': 'blah'}
    invalid = {'listeners': {'*:8080': listener}}

    if path == 'certificates':
        listener['tls'] = {'certificate': 'default'}

    else:
        invalid['settings'] = {'js_module': 'default'}

    logged = {
        'json': r'failed to restore previous configuration: invalid JSON at line',
        'invalid': r'the previous configuration is invalid',
        'unreadable': r'cannot read ".+conf\.json"',
    }[reason]

    try:
        unit_run(state_dir=str(statedir))

        if path == 'certificates':
            client_tls.certificate()
        else:
            client.conf(
                'export default {f: () => "routes"};', '/js_modules/default'
            )

        assert 'default' in client.conf_get(f'/{path}'), 'uploaded'

        unit_stop()

        conf_json.unlink(missing_ok=True)

        if reason == 'unreadable':
            conf_json.mkdir()

        elif reason == 'json':
            conf_json.write_text('{"listeners": {')

        else:
            conf_json.write_text(json.dumps(invalid))

        unit_run(state_dir=str(statedir))

        assert Log.wait_for_record(logged), 'reason'
        assert Log.wait_for_record(
            r'\[warn\].+unitd runs with an empty configuration'
        ), 'refused'
        assert client.conf_delete(f'/{path}/default')['error'] == (
            'The stored configuration was not applied.'
        ), 'kept'
        assert 'default' in client.conf_get(f'/{path}'), 'still listed'

        # A change cannot be stored over a directory.
        if reason == 'unreadable':
            conf_json.rmdir()

        assert 'success' in client.conf('[]', 'routes'), 'change'
        assert 'success' in client.conf_delete(f'/{path}/default')

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


@pytest.mark.parametrize('name', ['conf.json', 'version'])
def test_state_store_unreadable_logged(requires_restart, skip_alert, name):
    """A state file that unitd cannot read does not pass in silence."""

    skip_alert(r'cannot read ')

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    try:
        (statedir / 'conf.json').write_text(
            json.dumps(port_map.expected(SMALL_CONF))
        )
        (statedir / name).unlink(missing_ok=True)
        (statedir / name).mkdir()

        unit_run(state_dir=str(statedir))

        assert Log.wait_for_record(
            rf'\[alert\] .+cannot read ".+{name}": it is not a regular file'
        ), 'the log names the file'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def test_state_store_refused_not_stored(requires_restart, skip_alert):
    """A new router can refuse a configuration that runs but was never stored.
    The log must not name the older conf.json as the refused one."""

    skip_alert(
        r'failed to store current configuration',
        r'unlink\(.+conf\.json\.tmp.+ failed',
        r'state store child \d+ failed',
        r'bind\(.+\) failed',
        r'failed to apply new conf',
        r'failed to apply previous configuration',
        r'process \d+ exited on signal 9',
        r'sendmsg.+failed',
    )

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    port = port_map.port(8080)

    try:
        (statedir / 'conf.json.tmp').mkdir()

        main = int(unit_run(state_dir=str(statedir))['pid'])

        assert 'error' in client.conf(SMALL_CONF), 'not stored'
        assert client.get()['status'] == 200, 'runs'

        router = subprocess.check_output(
            ['pgrep', '-P', str(main), '-f', 'unit: router']
        )

        with socket.socket() as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)

            # Take the port while main cannot start a new router.
            os.kill(main, signal.SIGSTOP)
            try:
                os.kill(int(router), signal.SIGKILL)

                for _ in range(100):
                    try:
                        sock.bind(('0.0.0.0', port))
                        break
                    except OSError:
                        time.sleep(0.05)

                sock.listen()

            finally:
                os.kill(main, signal.SIGCONT)

            assert Log.wait_for_record(
                r'\[warn\].+unitd runs with an empty configuration, because '
                r'the last one, which was not stored, was not applied'
            ), 'the log says what was refused'

        assert not Log.findall(r'the stored one'), 'conf.json is not blamed'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


# What unitd runs after it refused the stored file, and where the file goes.
REFUSED = (
    r'\[warn\].+runs with an empty configuration, because the stored one was '
    r'not applied, .+; ".+conf\.json" is .+ kept as ".+conf\.json\.rejected"'
)

REJECTED_CONF = {
    "listeners": {
        "*:8080": {"pass": "routes"},
        "*:8081": {
            "pass": "routes",
            "tls": {
                "certificate": "default",
                "conf_commands": {"NoSuchCommand": "1"},
            },
        },
    },
    "routes": [{"action": {"return": 204}}],
}


@pytest.mark.parametrize('reason', ['corrupted', 'invalid', 'router'])
def test_state_store_rejected_kept(
    requires_restart, skip_alert, reason
):
    """The first store after a refused start keeps the refused file.

    unitd runs an empty configuration then, so a PUT of one section stores
    a file without the listeners and applications of the refused one."""

    if reason == 'router':
        try:
            with open('/proc/sys/net/ipv4/ip_nonlocal_bind') as f:
                if f.read().strip() != '0':
                    pytest.skip('ip_nonlocal_bind lets 192.0.2.1 be bound')
        except OSError:
            pass

    skip_alert(
        r'failed to restore previous configuration',
        r'the previous configuration is invalid',
        r'failed to apply previous configuration',
        r'failed to apply new conf',
        r'bind\(.+\) failed',
        r'unlink\(".+conf\.json\.tmp"\) failed',
        r'failed to store current configuration',
        r'state store child \d+ failed',
    )

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    conf_json = statedir / 'conf.json'
    rejected = statedir / 'conf.json.rejected'

    try:
        if reason == 'router':
            # An address for documentation (RFC 5737): bind() fails.
            content = '{"listeners": {"192.0.2.1:8080": {"pass": "routes"}}, '
            content += '"routes": []}'
            why = r'bind\(.+\) failed'

        elif reason == 'invalid':
            content = '{"listeners": {"*:8080": {"pass": "blah"}}}'
            why = r'the previous configuration is invalid at "/listeners.+": .'

        else:
            content = '{"listeners": {"*:8080": {"pass": "rou'
            why = r'invalid JSON at line 1, column \d+: .'

        conf_json.write_text(content)
        conf_json.chmod(0o640)
        rejected.write_text('an older copy')

        unit_run(state_dir=str(statedir))

        assert client.conf_get('listeners') == {}, 'nothing restored'
        assert conf_json.read_text() == content, 'the start keeps the file'
        assert rejected.read_text() == 'an older copy', 'no copy yet'
        assert Log.wait_for_record(rf'\[alert\].+{why}'), 'the log says why'
        assert Log.wait_for_record(REFUSED), 'the log names the file'

        # A store that fails must not use up the copy.
        (statedir / 'conf.json.tmp').mkdir()
        assert 'error' in client.conf('[]', 'routes'), 'failed store'
        assert conf_json.read_text() == content, 'the file is still there'
        (statedir / 'conf.json.tmp').rmdir()

        assert 'success' in client.conf('[]', 'routes'), 'first store'

        assert rejected.read_text() == content, 'copy'
        assert rejected.stat().st_mode & 0o777 == 0o640, 'mode of the copy'
        assert json.loads(conf_json.read_text())['listeners'] == {}, 'stored'
        assert Log.wait_for_record(
            r'\[warn\].+conf\.json" is kept as ".+conf\.json\.rejected"'
        ), 'the log names the copy'

        assert 'success' in client.conf(SMALL_CONF), 'second store'
        assert rejected.read_text() == content, 'the copy stays'

        unit_stop()
        unit_run(state_dir=str(statedir))

        assert 'success' in client.conf({}, 'settings'), 'store after a restart'
        assert rejected.read_text() == content, 'a good start keeps no copy'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def test_state_store_rejected_symlink(requires_restart, skip_alert):
    """The copy of a conf.json that is a symlink holds what it points to."""

    skip_alert(r'the previous configuration is invalid')

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    target = statedir / 'target'
    rejected = statedir / 'conf.json.rejected'
    content = '{"listeners": {"*:8080": {"pass": "blah"}}}'

    try:
        target.write_text(content)
        (statedir / 'conf.json').symlink_to(target)

        unit_run(state_dir=str(statedir))

        assert 'success' in client.conf('[]', 'routes'), 'store'
        assert not rejected.is_symlink(), 'a file'
        assert rejected.read_text() == content, 'copy'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


@pytest.mark.parametrize('lost', ['removed', 'not a directory'])
def test_state_store_rejected_symlink_lost(requires_restart, skip_alert, lost):
    """A link that points to no file does not replace an older copy."""

    skip_alert(r'the previous configuration is invalid')

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    target = statedir / 'dir' / 'target'
    rejected = statedir / 'conf.json.rejected'
    older = '{"routes": []}'

    try:
        target.parent.mkdir()
        target.write_text('{"listeners": {"*:8080": {"pass": "blah"}}}')
        (statedir / 'conf.json').symlink_to(target)
        rejected.write_text(older)

        unit_run(state_dir=str(statedir))
        target.unlink()

        if lost == 'not a directory':
            target.parent.rmdir()
            target.parent.write_text('')

        assert 'success' in client.conf('[]', 'routes'), 'store'
        assert rejected.read_text() == older, 'the older copy is kept'
        assert not rejected.is_symlink(), 'not the link'
        assert Log.wait_for_record(
            r'\[warn\].+conf\.json" points to no file'
        ), 'the log says so'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def test_state_store_rejected_not_kept(requires_restart, skip_alert):
    """A refused file that cannot be kept is not replaced, and the log says
    so."""

    skip_alert(
        r'the previous configuration is invalid',
        r'rename\(.+\) failed',
        r'cannot be kept as',
        r'failed to store current configuration',
        r'state store child \d+ failed',
    )

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    conf_json = statedir / 'conf.json'
    content = '{"listeners": {"*:8080": {"pass": "blah"}}}'

    try:
        conf_json.write_text(content)
        (statedir / 'conf.json.rejected').mkdir()

        unit_run(state_dir=str(statedir))

        assert 'error' in client.conf('[]', 'routes'), 'store'
        assert conf_json.read_text() == content, 'the file is still there'
        assert not (statedir / 'conf.json.tmp').exists(), 'no temporary'
        assert not (statedir / 'version').exists(), 'no version'
        assert Log.wait_for_record(
            r'\[alert\].+conf\.json" cannot be kept as '
            r'".+conf\.json\.rejected", so it is not replaced'
        ), 'the log says so'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def test_state_store_rejected_tls_listener(
    requires_restart, require, skip_alert
):
    """A TLS listener that cannot be set up at start does not stop the
    others, and the configuration stays."""

    require({'modules': {'openssl': 'any'}})

    skip_alert(
        r'failed to set up TLS',
        r'SSL_CONF_cmd',
        r'nxt_openssl_chain_file\(\) failed',
        r'failed to apply',
    )

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    try:
        unit_run(state_dir=str(statedir))
        client_tls.certificate()
        assert 'success' in client.conf(SMALL_CONF), 'unitd writes "version"'
        unit_stop()

        conf = port_map.expected(REJECTED_CONF)
        (statedir / 'conf.json').write_text(json.dumps(conf))

        unit_run(state_dir=str(statedir))
        waitforsocket(port_map.port(8080))

        assert client.get()['status'] == 204, 'the plain listener'
        assert client.conf_get('listeners') == conf['listeners'], 'conf stays'
        with pytest.raises(ConnectionRefusedError):
            socket.create_connection(('127.0.0.1', port_map.port(8081)))

        # The test wrote this conf.json over the one of unitd, and the log is
        # the only sign for the one who did it.
        assert Log.wait_for_record(
            r'\[alert\].+failed to set up TLS for the listener '
            rf'"[^"]*:{port_map.port(8081)}" .+ the listener is not opened'
        ), 'the log names the listener'
        assert Log.wait_for_record(r'NoSuchCommand'), 'the log says why'

        # A change from a client is still all or nothing.
        assert 'error' in client.conf('[]', 'routes'), 'refused change'
        assert client.get()['status'] == 204, 'still runs'

        # A new certificate of the closed listener is stored, and the upload
        # says that it is not applied.  The reason is the listener or the
        # certificate: a 512 bit key is too short for any level.
        client_tls.certificate('default', False)
        assert 'error' in client_tls.certificate_load(
            'default'
        ), 'the listener stays closed'
        assert client.get()['status'] == 204, 'runs on'

        subprocess.check_output(
            [
                'openssl', 'req', '-x509', '-nodes', '-newkey', 'rsa:512',
                '-subj', '/CN=default/',
                '-out', f'{option.temp_dir}/default.crt',
                '-keyout', f'{option.temp_dir}/default.key',
            ],
            stderr=subprocess.STDOUT,
        )
        assert 'error' in client_tls.certificate_load(
            'default'
        ), 'a refused certificate'
        assert client.get()['status'] == 204, 'runs on after a refusal'
        client_tls.certificate('default', False)
        assert 'error' in client_tls.certificate_load(
            'default'
        ), 'a good certificate again'

        # The operator corrects the value.
        assert 'success' in client.conf_delete(
            f'listeners/*:{port_map.port(8081)}/tls/conf_commands'
        ), 'correct'
        assert (
            client_tls.get_ssl(port=8081)['status'] == 204
        ), 'the TLS listener'
        assert not (statedir / 'conf.json.rejected').exists(), 'no copy'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


@pytest.mark.parametrize('version', ['missing', 'unreadable'])
def test_state_store_rejected_tls_listener_foreign(
    requires_restart, require, skip_alert, version
):
    """A conf.json with no version file that unitd can read applies as a
    whole: whoever wrote it sees no listener when it was refused."""

    require({'modules': {'openssl': 'any'}})

    skip_alert(
        r'failed to apply previous configuration',
        r'failed to apply new conf',
        r'SSL_CONF_cmd',
        r'cannot read ',
        r'rename\(',
        r'failed to store current configuration',
        r'state store child \d+ failed',
    )

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    try:
        unit_run(state_dir=str(statedir))
        client_tls.certificate()
        unit_stop()

        assert not (statedir / 'version').exists(), 'nothing stored yet'

        if version == 'unreadable':
            (statedir / 'version').mkdir()

        conf = json.dumps(port_map.expected(REJECTED_CONF))
        (statedir / 'conf.json').write_text(conf)

        unit_run(state_dir=str(statedir))

        assert Log.wait_for_record(
            r'failed to apply previous configuration'
        ), 'refused'
        assert Log.wait_for_record(REFUSED), 'the log names the file'
        assert client.conf_get('listeners') == {}, 'no listener'
        with pytest.raises(ConnectionRefusedError):
            socket.create_connection(('127.0.0.1', port_map.port(8080)))

        if version == 'unreadable':
            assert 'error' in client.conf(SMALL_CONF), 'version stays'
            assert (statedir / 'conf.json').read_text() == conf, 'no store'
            (statedir / 'version').rmdir()

        assert 'success' in client.conf(SMALL_CONF), 'a new store'
        assert (statedir / 'conf.json.rejected').read_text() == conf, 'kept'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)


def test_state_store_rejected_tls_listener_released(
    requires_restart, require, skip_alert, monkeypatch
):
    """The configuration that ran without its TLS listener is released."""

    require({'modules': {'openssl': 'any', 'python': 'any'}})

    skip_alert(r'failed to set up TLS', r'SSL_CONF_cmd')

    # unit_run() checks that /status lists no application.
    monkeypatch.setattr(Status, '_check_zeros', lambda: None)

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))

    try:
        unit_run(state_dir=str(statedir))
        client_tls.certificate()
        assert 'success' in client.conf(SMALL_CONF), 'unitd writes "version"'
        unit_stop()

        conf = json.loads(json.dumps(REJECTED_CONF))
        conf['listeners']['*:8080']['pass'] = 'applications/empty'
        conf['applications'] = {
            "empty": {
                "type": "python",
                "processes": 1,
                "path": f'{Path(__file__).parent}/python/empty',
                "module": "wsgi",
            }
        }
        (statedir / 'conf.json').write_text(
            json.dumps(port_map.expected(conf))
        )

        unit_run(state_dir=str(statedir))
        waitforsocket(port_map.port(8080))

        assert client.get()['status'] == 200, 'the plain listener'
        assert 'success' in client.conf(
            {"listeners": {}, "applications": {}}
        ), 'remove all'

        assert Log.wait_for_record(
            r'app process \d+ exited'
        ), 'the application stops'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)
