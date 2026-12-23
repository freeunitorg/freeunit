"""A unitd that runs as root without CAP_SETGID cannot start discovery:
discovery switches to the unprivileged user, and setgid() fails.  Main
starts the controller and the router only when discovery reports the
modules, so main must exit rather than stay up with a control socket that
no process accepts on.  This is what a Kubernetes pod with runAsUser: 0
and "capabilities: {drop: [ALL]}" does.

Each test starts its own unitd and reads its log.  No TCP port is used.
"""
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

import pytest

from unit.option import option
from unit.utils import public_dir


@pytest.mark.parametrize('caps', ['-all,+setuid', '-all'])
def test_discovery_creds_root_without_setgid(require, caps):
    require({'privileged_user': True})

    if shutil.which('setpriv') is None:
        pytest.skip('requires setpriv(1)')

    unitd = f'{option.current_dir}/build/sbin/unitd'
    if not Path(unitd).is_file():
        pytest.skip('could not find unitd')

    work = tempfile.mkdtemp(prefix='unit-test-discovery-creds-')
    public_dir(work)
    Path(f'{work}/state').mkdir()
    log = Path(f'{work}/unit.log')

    process = subprocess.Popen(
        [
            'setpriv',
            '--inh-caps=-all',
            f'--bounding-set={caps}',
            '--',
            unitd,
            '--no-daemon',
            '--modulesdir',
            f'{option.current_dir}/build/lib/unit/modules',
            '--statedir',
            f'{work}/state',
            '--pid',
            f'{work}/unit.pid',
            '--log',
            str(log),
            '--control',
            f'unix:{work}/control.unit.sock',
            '--tmpdir',
            work,
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )

    try:
        code = process.wait(timeout=10)

    except subprocess.TimeoutExpired:
        os.killpg(process.pid, 9)
        process.wait()
        code = None

    text = ''
    if log.exists():
        text = log.read_text(encoding='utf-8', errors='replace')

    try:
        assert code is not None, f'unitd exits:\n{text}'
        assert code != 0, f'unitd exits with an error:\n{text}'
        assert 'setgid(' in text, f'setgid alert:\n{text}'
        assert 'discovery process' in text and 'exiting' in text, (
            f'discovery alert:\n{text}'
        )

    finally:
        shutil.rmtree(work, ignore_errors=True)
