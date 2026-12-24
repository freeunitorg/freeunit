"""unitd command-line options that the shared unitd of the suite never uses."""

import json
import signal
import time
from pathlib import Path

import pytest

from unit.option import option
from unit.unitd import Unitd
from unit.utils import waitforfiles


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def test_unitd_pid_none(unitd):
    default = unitd.default_paths()['--pid']
    existed = default.exists()

    Path(unitd.state).mkdir()
    Path(f'{unitd.state}/conf.json').write_text(
        json.dumps(unitd.returning(204)), encoding='utf-8'
    )

    unitd.start(pid='none')

    assert waitforfiles(unitd.listener, unitd.control), unitd.read_log()
    assert unitd.get()['status'] == 204, 'running'

    assert not Path(unitd.pid).exists(), 'no pid file'
    assert default.exists() == existed, f'{default} untouched'
    assert not Path('none').exists(), 'no pid file named "none"'


def test_unitd_control_none(unitd):
    default = unitd.default_paths()['--control']
    existed = default.exists()

    # With no control API the configuration comes from the state directory.
    Path(unitd.state).mkdir()
    Path(f'{unitd.state}/conf.json').write_text(
        json.dumps(unitd.returning(204)), encoding='utf-8'
    )

    unitd.start(control='none')

    assert waitforfiles(unitd.listener), unitd.read_log()
    assert unitd.get()['status'] == 204, 'running'

    assert not Path(unitd.control).exists(), 'no control socket'
    assert default.exists() == existed, f'{default} untouched'

    unitd.stop()

    assert unitd.process.returncode == 0, 'clean exit without a socket'


def test_unitd_log_cannot_be_opened(unitd):
    # A regular file where the directory should be: open() fails with
    # ENOTDIR, for root too.
    Path(unitd.state).mkdir()
    Path(f'{unitd.dir}/file').touch()
    log = f'{unitd.dir}/file/unit.log'

    unitd.start('--log', log)

    assert unitd.process.wait(timeout=30) == 1, 'exit status'

    # There is no log file, so the reason goes to stderr.  A second alert
    # would be the unlink() at exit of a pid file that was never created.
    stderr = Path(unitd.stderr).read_text(encoding='utf-8')
    alerts = [line for line in stderr.splitlines() if '[alert]' in line]

    assert len(alerts) == 1, stderr
    assert f'unable to open the log file: open("{log}") failed' in alerts[0]
    assert 'Not a directory' in alerts[0], 'errno'


def test_unitd_log_cannot_be_reopened(unitd):
    unitd.start()

    assert waitforfiles(unitd.control), unitd.read_log()

    # A directory at the path of the log: open() fails, for root too.
    moved = f'{unitd.dir}/moved.log'
    Path(unitd.log).rename(moved)
    Path(unitd.log).mkdir()

    unitd.process.send_signal(signal.SIGUSR1)

    # The old file stays in use, and it gets the reason.
    text = f'open("{unitd.log}") failed'

    for _ in range(50):
        if text in Path(moved).read_text(encoding='utf-8'):
            break

        time.sleep(0.1)

    else:
        pytest.fail('no reason in the log')


def test_unitd_state_certificate_not_loaded(unitd):
    if 'openssl' not in option.available['modules']:
        pytest.skip('requires OpenSSL')

    certs = Path(f'{unitd.state}/certs')
    certs.mkdir(parents=True)
    (certs / 'junk').write_text('not a certificate', encoding='utf-8')
    (certs / 'gone').symlink_to(certs / 'missing')

    unitd.start()

    # The control socket is there before the controller reads the directory.
    for text in (
        'the stored certificate "junk" is not loaded',
        f'open("{certs}/gone") failed',
    ):
        unitd.wait_for(lambda: text in unitd.read_log(), text)
