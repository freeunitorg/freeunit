import json
import shutil
import tempfile
from pathlib import Path

import pytest
from conftest import unit_run, unit_stop
from unit.applications.lang.python import ApplicationPython
from unit.status import Status

prerequisites = {'modules': {'python': 'any'}, 'features': {'isolation': True}}

client = ApplicationPython()


def test_python_isolation_idmap_range_stored(
    is_su, require, requires_restart, monkeypatch, wait_for_record
):
    """Earlier versions accepted any number.  unitd still loads a stored
    configuration with one out of the range."""

    if not is_su:
        pytest.skip('requires root')

    require({'features': {'isolation': ['user']}})

    app = {
        'type': client.get_application_type(),
        'processes': {'spare': 0},
        'module': 'wsgi',
        'isolation': {
            'namespaces': {'credential': True},
            'uidmap': [{'container': 0, 'host': 0, 'size': 4294967296}],
            'gidmap': [{'container': -1, 'host': 0, 'size': 1}],
        },
    }

    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    (statedir / 'conf.json').write_text(
        json.dumps({'listeners': {}, 'applications': {'app': app}})
    )

    # unit_run() checks that /status lists no application.  The stored
    # configuration has one.
    monkeypatch.setattr(Status, '_check_zeros', lambda: None)

    try:
        unit_run(state_dir=str(statedir))

        assert client.conf_get('applications/app') == app, 'stored'

        for name, path in (
            ('size', 'uidmap/0/size'),
            ('container', 'gidmap/0/container'),
        ):
            assert wait_for_record(
                rf'\[warn\].+the restored configuration has a deprecated value '
                rf'at "/applications/app/isolation/{path}": '
                rf'The "{name}" number must be between 0 and {2**32 - 1}'
            ), f'{name} warning'

        assert 'success' in client.conf({}, 'settings'), 'update'

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)
