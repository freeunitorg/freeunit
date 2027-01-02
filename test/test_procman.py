import shutil
import time

import pytest

from conftest import unit_ps
from unit.applications.lang.python import ApplicationPython
from unit.option import option

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()


@pytest.fixture(autouse=True)
def setup_method_fixture(temp_dir):
    client.app_name = f'app-{temp_dir.split("/")[-1]}'
    client.app_proc = f'applications/{client.app_name}/processes'
    client.load('empty', client.app_name)


def pids_for_process(count=None, timeout=10, exits=False, most=None):
    """With "count", wait until so many processes run: a start or an exit
    can be slow.  A check of "idle_timeout" passes a shorter "timeout".

    The wait ends as soon as "count" is passed: more processes after a
    start, or with "exits" fewer after an exit.  A wrong number must not
    pass when a later start or exit corrects it.  During an exit, "most" is
    the number before the wait, and more processes than that end it too.

    A check of "idle_timeout" accepts an exit up to about "timeout" late.
    This is on purpose, for slow hosts.  A slow "ps" adds its own time."""

    # A deadline, not a number of tries: one "ps" can take most of a second.
    deadline = time.monotonic() + timeout

    while True:
        # Do not sleep past the deadline: the last "ps" starts about then.
        time.sleep(max(0, min(0.2, deadline - time.monotonic())))
        output = unit_ps('ax')

        pids = {
            line.split(None, 1)[0]
            for line in output.splitlines()
            if f'unit: "{client.app_name}" application' in line
        }

        if (
            count is None
            or (len(pids) <= count if exits else len(pids) >= count)
            or (most is not None and len(pids) > most)
            or time.monotonic() >= deadline
        ):
            break

    return pids


def wait_for_exit(old, count):
    """A change of the configuration replaces the application.  Wait until
    the processes of the old one are gone, so that no count includes them.
    There must never be more than "count" new processes."""
    deadline = time.monotonic() + 10

    while True:
        pids = pids_for_process()
        assert len(pids - old) <= count, 'too many new processes'

        if not pids & old:
            return

        assert time.monotonic() < deadline, 'old processes exit'


def conf_proc(conf, path=None):
    if path is None:
        path = client.app_proc

    assert 'success' in client.conf(conf, path), 'configure processes'


def stop_all():
    assert 'success' in client.conf({"listeners": {}, "applications": {}})

    assert len(pids_for_process(0, exits=True)) == 0, 'stop all'


@pytest.mark.skip('not yet')
def test_python_processes_idle_timeout_zero():
    conf_proc({"spare": 0, "max": 2, "idle_timeout": 0})

    client.get()
    assert len(pids_for_process()) == 0, 'idle timeout 0'


def test_python_prefork():
    conf_proc('2')

    pids = pids_for_process(2)
    assert len(pids) == 2, 'prefork 2'

    client.get()
    assert pids_for_process() == pids, 'prefork still 2'

    conf_proc('4')
    wait_for_exit(pids, 4)

    pids = pids_for_process(4)
    assert len(pids) == 4, 'prefork 4'

    client.get()
    assert pids_for_process() == pids, 'prefork still 4'

    stop_all()


@pytest.mark.skip('not yet')
def test_python_prefork_same_processes():
    conf_proc('2')
    pids = pids_for_process()

    conf_proc('4')
    pids_new = pids_for_process()

    assert pids.issubset(pids_new), 'prefork same processes'


@pytest.mark.slow
def test_python_ondemand():
    conf_proc({"spare": 0, "max": 8, "idle_timeout": 4})

    assert len(pids_for_process()) == 0, 'on-demand 0'

    client.get()
    pids = pids_for_process(1)
    assert len(pids) == 1, 'on-demand 1'

    client.get()
    assert pids_for_process() == pids, 'on-demand still 1'

    time.sleep(4)

    pids = pids_for_process(0, 2, exits=True, most=1)
    assert len(pids) == 0, 'on-demand stop idle'

    stop_all()


@pytest.mark.slow
def test_python_scale_updown():
    conf_proc({"spare": 2, "max": 8, "idle_timeout": 4})

    pids = pids_for_process(2)
    assert len(pids) == 2, 'updown 2'

    client.get()
    pids_new = pids_for_process(3)
    assert len(pids_new) == 3, 'updown 3'
    assert pids.issubset(pids_new), 'updown 3 only 1 new'

    client.get()
    assert pids_for_process() == pids_new, 'updown still 3'

    time.sleep(4)

    pids = pids_for_process(2, 2, exits=True, most=3)
    assert len(pids) == 2, 'updown stop idle'

    client.get()
    pids_new = pids_for_process(3)
    assert len(pids_new) == 3, 'updown again 3'
    assert pids.issubset(pids_new), 'updown again 3 only 1 new'

    stop_all()


def test_python_reconfigure():
    conf_proc({"spare": 2, "max": 6, "idle_timeout": 4})

    pids = pids_for_process(2)
    assert len(pids) == 2, 'reconf 2'

    client.get()
    pids_new = pids_for_process(3)
    assert len(pids_new) == 3, 'reconf 3'
    assert pids.issubset(pids_new), 'reconf 3 only 1 new'

    conf_proc('6', f'{client.app_proc}/spare')
    wait_for_exit(pids_new, 6)

    pids = pids_for_process(6)
    assert len(pids) == 6, 'reconf 6'

    client.get()
    assert pids_for_process() == pids, 'reconf still 6'

    stop_all()


@pytest.mark.slow
def test_python_idle_timeout():
    conf_proc({"spare": 0, "max": 6, "idle_timeout": 6})

    client.get()
    pids = pids_for_process(1)
    assert len(pids) == 1, 'idle timeout 1'

    time.sleep(3)

    client.get()

    time.sleep(3)

    pids_new = pids_for_process()
    assert len(pids_new) == 1, 'idle timeout still 1'
    assert pids_for_process() == pids, 'idle timeout still 1 same pid'

    time.sleep(3)

    pids = pids_for_process(0, 2, exits=True, most=1)
    assert len(pids) == 0, 'idle timed out'


@pytest.mark.slow
def test_python_processes_connection_keepalive():
    conf_proc({"spare": 0, "max": 6, "idle_timeout": 5})

    (_, sock) = client.get(
        headers={'Host': 'localhost', 'Connection': 'keep-alive'},
        start=True,
        read_timeout=1,
    )
    assert len(pids_for_process(1)) == 1, 'keepalive connection 1'

    time.sleep(5)

    assert (
        len(pids_for_process(0, 2, exits=True, most=1)) == 0
    ), 'keepalive connection 0'

    sock.close()


def test_python_processes_access():
    conf_proc('1')

    path = f'/{client.app_proc}'
    assert 'error' in client.conf_get(f'{path}/max')
    assert 'error' in client.conf_get(f'{path}/spare')
    assert 'error' in client.conf_get(f'{path}/idle_timeout')


def test_python_processes_invalid():
    assert 'error' in client.conf(
        {"spare": -1}, client.app_proc
    ), 'negative spare'
    assert 'error' in client.conf({"max": -1}, client.app_proc), 'negative max'
    assert 'error' in client.conf(
        {"idle_timeout": -1}, client.app_proc
    ), 'negative idle_timeout'
    assert 'error' in client.conf(
        {"spare": 2}, client.app_proc
    ), 'spare gt max default'
    assert 'error' in client.conf(
        {"spare": 2, "max": 1}, client.app_proc
    ), 'spare gt max'
    assert 'error' in client.conf(
        {"spare": 0, "max": 0}, client.app_proc
    ), 'max zero'


def test_python_restart(temp_dir):
    shutil.copyfile(
        f'{option.test_dir}/python/restart/v1.py', f'{temp_dir}/wsgi.py'
    )

    client.load(
        temp_dir,
        name=client.app_name,
        processes=1,
        environment={'PYTHONDONTWRITEBYTECODE': '1'},
    )

    b = client.get()['body']
    assert b == "v1", 'process started'

    shutil.copyfile(
        f'{option.test_dir}/python/restart/v2.py', f'{temp_dir}/wsgi.py'
    )

    b = client.get()['body']
    assert b == "v1", 'still old process'

    assert 'success' in client.conf_get(
        f'/control/applications/{client.app_name}/restart'
    ), 'restart processes'

    b = client.get()['body']
    assert b == "v2", 'new process started'

    assert 'error' in client.conf_get(
        '/control/applications/blah/restart'
    ), 'application incorrect'

    assert 'error' in client.conf_delete(
        f'/control/applications/{client.app_name}/restart'
    ), 'method incorrect'


@pytest.mark.slow
def test_python_restart_longstart():
    client.load(
        'restart',
        name=client.app_name,
        module="longstart",
        processes={"spare": 1, "max": 2, "idle_timeout": 5},
    )

    assert len(pids_for_process(1)) == 1, 'longstarts == 1'

    client.get()

    pids = pids_for_process(2)
    assert len(pids) == 2, 'longstarts == 2'

    assert 'success' in client.conf_get(
        f'/control/applications/{client.app_name}/restart'
    ), 'restart processes'

    # wait for longstarted app
    time.sleep(2)

    # The old process can still be there, and the new one not yet.
    deadline = time.monotonic() + 10

    while True:
        new_pids = pids_for_process()
        assert len(new_pids - pids) <= 1, 'restart 1 new'

        if (
            new_pids and not new_pids & pids
        ) or time.monotonic() >= deadline:
            break

    assert len(new_pids) == 1, 'restart 1'

    assert len(new_pids.intersection(pids)) == 0, 'restart all new'
