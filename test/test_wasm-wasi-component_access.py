import json
import shutil
import tempfile
from pathlib import Path

import pytest

from conftest import unit_run, unit_stop
from unit.applications.proto import ApplicationProto

client = ApplicationProto()

# Both modules.  The file has the longer name, so the CI legs of both run it.
APPS = {
    'wasm': {
        'module': '/x.wasm',
        'request_handler': 'request',
        'malloc_handler': 'malloc',
        'free_handler': 'free',
    },
    'wasm-wasi-component': {'component': '/x.wasm'},
}

INVALID = [1, None, ['/tmp'], '/tmp\0/etc']


@pytest.fixture(params=APPS)
def app(request, require):
    require({'modules': {request.param: 'any'}})

    return {
        'type': request.param,
        'processes': {'spare': 0},
        'access': {'filesystem': ['/tmp', *INVALID]},
        **APPS[request.param],
    }


def test_wasm_access_filesystem_invalid(app):
    for value in INVALID:
        app['access']['filesystem'] = ['/tmp', value]
        resp = client.conf({'app': app}, 'applications')

        assert '"filesystem" array must' in resp.get('detail', ''), value
        assert resp['location']['path'].endswith('/filesystem/1'), value

    app['access']['filesystem'] = ['/tmp']
    assert 'success' in client.conf({'app': app}, 'applications')


def test_wasm_access_filesystem_stored(
    app, requires_restart, skip_alert, wait_for_record
):
    reason = 'the previous configuration is invalid: The "filesystem" array'

    skip_alert(reason)
    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    (statedir / 'conf.json').write_text(
        json.dumps({'applications': {'app': app}})
    )

    try:
        unit_run(state_dir=str(statedir))

        assert wait_for_record(
            rf'{reason}.+Location: "/applications/app/access/filesystem/1"'
        )
        assert client.conf_get('applications') == {}

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)
