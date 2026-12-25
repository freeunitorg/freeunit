"""A router that dies while it applies its first configuration.

The death says nothing about the configuration, so the next router gets the
same one.  Only a configuration in which several routers died in a row is
given up, because the control API has to open at some time.
"""

import json
import os
import signal
from pathlib import Path

import pytest

from unit.http import HTTP1
from unit.unitd import Unitd

prerequisites = {'modules': {'python': 'any'}}

pytestmark = pytest.mark.skipif(
    not Path('/proc/self/task').is_dir(), reason='needs /proc'
)

client = HTTP1()

# The import does not end while the file "gate" exists, so the router waits
# for the application and does not finish to apply the configuration.
WSGI = '''
import os
import time

GATE = os.path.join(os.path.dirname(__file__), 'gate')

while os.path.exists(GATE):
    time.sleep(0.05)


def application(environ, start_response):
    start_response('204', [])
    return []
'''


@pytest.fixture
def unitd():
    instance = Unitd()
    # unitd makes certs/ and scripts/ in it, but not the directory.
    Path(instance.state).mkdir()

    yield instance

    gate(instance).unlink(missing_ok=True)
    instance.stop()


def gate(unitd):
    return Path(f'{unitd.dir}/app/gate')


def slow_application(unitd):
    app = Path(f'{unitd.dir}/app')
    app.mkdir()
    (app / 'wsgi.py').write_text(WSGI, encoding='utf-8')
    app.chmod(0o755)
    gate(unitd).touch()

    return {
        "listeners": {f"unix:{unitd.listener}": {"pass": "applications/app"}},
        "applications": {
            "app": {
                "type": "python",
                "processes": 1,
                "path": str(app),
                "module": "wsgi",
            }
        },
    }


def children(pid):
    try:
        text = Path(f'/proc/{pid}/task/{pid}/children').read_text()
    except OSError:
        return []

    return [int(child) for child in text.split()]


def cmdline(pid):
    try:
        data = Path(f'/proc/{pid}/cmdline').read_bytes()
    except OSError:
        return ''

    return data.replace(b'\0', b' ').decode(errors='replace').strip()


def child(unitd, name):
    for pid in children(unitd.process.pid):
        if cmdline(pid) == f'unit: {name}':
            return pid

    return None


def prototypes(unitd):
    """The prototypes whose application process has started."""
    return {
        pid
        for pid in children(unitd.process.pid)
        if '"app" prototype' in cmdline(pid) and children(pid)
    }


def kill_router(unitd, old=frozenset()):
    """Kills a router that applies its configuration.

    A killed router can leave its prototype for some time, so "old" has the
    prototypes of the routers before.  Returns the ones for the next call.
    """
    unitd.wait_for(lambda: prototypes(unitd) - old, 'no apply')
    old = old | prototypes(unitd)

    router = child(unitd, 'router')
    os.kill(router, signal.SIGKILL)
    unitd.wait_for(
        lambda: child(unitd, 'router') not in (None, router), 'no new router'
    )

    return old


def store(unitd, conf):
    path = Path(f'{unitd.state}/conf.json')
    path.write_text(json.dumps(conf), encoding='utf-8')


def get_config(unitd):
    resp = unitd.get('/config', addr=unitd.control)
    assert resp['status'] == 200, 'GET /config'

    return json.loads(resp['body'])


def status(unitd):
    """The status of the listener, or None when it does not answer."""
    try:
        return unitd.get()['status']
    except (OSError, KeyError, pytest.fail.Exception):
        return None


def test_controller_router_death_keeps_config(unitd):
    conf = slow_application(unitd)
    store(unitd, conf)
    unitd.start()

    kill_router(unitd)
    gate(unitd).unlink()

    unitd.wait_for(lambda: status(unitd) == 204, 'the listener is lost')
    assert get_config(unitd) == conf, 'the running configuration'

    # Before the fix this stored a configuration without all the rest.
    resp = client.put(
        url='/config/settings',
        body='{"http": {"max_body_size": 1048576}}',
        sock_type='unix',
        addr=unitd.control,
    )
    assert resp['status'] == 200, 'PUT after the death'

    stored = json.loads(Path(f'{unitd.state}/conf.json').read_text())
    assert stored['listeners'] == conf['listeners'], 'stored listeners'
    assert stored['applications'] == conf['applications'], 'stored apps'


def test_controller_router_death_keeps_config_file(unitd):
    conf = slow_application(unitd)
    path = Path(f'{unitd.dir}/config.json')
    path.write_text(json.dumps(conf), encoding='utf-8')
    unitd.start('--config', str(path))

    kill_router(unitd)
    gate(unitd).unlink()

    unitd.wait_for(lambda: status(unitd) == 204, 'the listener is lost')
    assert unitd.process.poll() is None, 'unitd runs'


def test_controller_router_death_gives_up(unitd):
    store(unitd, slow_application(unitd))
    unitd.start()

    old = frozenset()

    for _ in range(3):
        old = kill_router(unitd, old)

    unitd.wait_for(
        lambda: 'failed to apply previous configuration' in unitd.read_log(),
        'not given up',
    )
    assert (
        unitd.read_log().count('the next router gets the same configuration')
        == 2
    ), 'two routers got it again'
    assert get_config(unitd)['listeners'] == {}, 'the control API is open'

    resp = client.put(
        url='/config',
        body=json.dumps(unitd.returning(202)),
        sock_type='unix',
        addr=unitd.control,
    )
    assert resp['status'] == 200, 'the API can correct it'
    assert unitd.get()['status'] == 202, 'applied'
