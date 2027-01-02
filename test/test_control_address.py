import os

import pytest

from unit.unitd import Unitd


@pytest.fixture
def unitd():
    instance = Unitd()

    yield instance

    instance.stop()


def test_control_address_unix_one_char(unitd, monkeypatch):
    """The path of a Unix socket can have one character."""

    monkeypatch.chdir(unitd.dir)

    unitd.start(control='unix:a')
    unitd.wait_for(
        lambda: os.path.exists('a') or unitd.process.poll() is not None,
        'started',
    )

    assert unitd.get(url='/config', addr='a')['status'] == 200


@pytest.mark.parametrize('address', ['[', '[::1', 'unix:', 'unix:@'])
def test_control_address_invalid(unitd, address):
    """unitd does not start, and the log shows the address."""

    unitd.start(control=address)
    assert unitd.process.wait(timeout=10) != 0

    assert f'"{address}"' in unitd.read_log()
