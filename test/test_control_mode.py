import os
import stat

import pytest

from unit.unitd import Unitd
from unit.utils import waitforfiles


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def start(unitd, mode):
    unitd.start('--control-mode', mode)
    assert waitforfiles(unitd.control), unitd.read_log()

    return f'{stat.S_IMODE(os.lstat(unitd.control).st_mode):04o}'


@pytest.mark.parametrize(
    'mode, used',
    [('600', '0600'), ('0660', '0660'), ('0777', '0777')],
)
def test_control_mode_valid(unitd, mode, used):
    assert start(unitd, mode) == used
    assert '--control-mode' not in unitd.read_log(), 'no warning'


@pytest.mark.parametrize(
    'mode, used',
    [
        ('', '0600'),
        ('abc', '0600'),
        ('888', '0600'),
        ('0x1ff', '0600'),
        ('0', '0600'),
        ('66x', '0066'),
        ('1660', '0660'),
        ('100666', '0666'),
        ('-1', '0777'),
    ],
)
def test_control_mode_invalid(unitd, mode, used):
    """unitd starts, as before, and the log shows the mode that it uses."""

    assert start(unitd, mode) == used

    log = unitd.read_log()

    assert f'option "--control-mode {mode}" is not an octal mode' in log
    assert f'the mode of the control socket is {used}' in log
