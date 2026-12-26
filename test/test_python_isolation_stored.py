import json
import shutil
import tempfile
from pathlib import Path

import pytest
from conftest import unit_run, unit_stop
from unit.applications.lang.python import ApplicationPython

prerequisites = {'modules': {'python': 'any'}, 'features': {'isolation': True}}

client = ApplicationPython()


def test_python_isolation_idmap_range_stored(
    is_su, require, requires_restart, skip_alert, wait_for_record
):
    """Earlier versions accepted any number.  A stored configuration with one
    out of the range is not loaded."""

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
            'gidmap': [{'container': 0, 'host': 0, 'size': 1}],
        },
    }

    reason = (
        'the previous configuration is invalid at '
        '"/applications/app/isolation/uidmap/0/size": The "size" number'
    )

    skip_alert(reason)
    unit_stop()

    statedir = Path(tempfile.mkdtemp(prefix='unit-state-'))
    (statedir / 'conf.json').write_text(
        json.dumps({'listeners': {}, 'applications': {'app': app}})
    )

    try:
        unit_run(state_dir=str(statedir))

        assert wait_for_record(reason)
        assert client.conf_get('applications') == {}

    finally:
        unit_stop()
        shutil.rmtree(statedir, ignore_errors=True)
