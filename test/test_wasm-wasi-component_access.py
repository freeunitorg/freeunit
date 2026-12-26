import json
import shutil
import tempfile
from pathlib import Path

import pytest

from conftest import unit_run, unit_stop
from unit import port as port_map
from unit.applications.proto import ApplicationProto
from unit.status import Status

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


def test_wasm_access_filesystem_invalid(app, wait_for_record):
    # 1.37.3 accepted these entries, so they only get a warning; 1.38 refuses
    # them.
    assert 'success' in client.conf({'app': app}, 'applications')

    for i, value in enumerate(INVALID, 1):
        assert wait_for_record(
            rf'\[warn\].+a deprecated value at ".+/filesystem/{i}": '
            r'The "filesystem" array must'
        ), value


def test_wasm_access_filesystem_stored(
    app, monkeypatch, requires_restart, skip_alert, wait_for_record
):
    # Earlier versions accepted these entries, so a stored one only gets a
    # warning.
    conf = {
        'listeners': {'*:8080': {'pass': 'applications/app'}},
        'applications': {'app': app},
    }

    skip_alert(r'failed to create initial state')
    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    (statedir / 'conf.json').write_text(json.dumps(port_map.expected(conf)))

    # unit_run() checks that /status lists no application.
    monkeypatch.setattr(Status, '_check_zeros', lambda: None)

    try:
        unit_run(state_dir=str(statedir))

        # There is no module file, but the directories are read before it.
        assert client.get()['status'] == 503

        for i, value in enumerate(INVALID, 1):
            records = [rf'a deprecated value at ".+/filesystem/{i}"']

            # The wasm module opens a path with a NUL up to the NUL.
            if app['type'] != 'wasm' or not isinstance(value, str):
                records.append(rf'skipped "filesystem" entry {i}:')

            for record in records:
                assert wait_for_record(rf'\[warn\].+{record}'), value

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)
