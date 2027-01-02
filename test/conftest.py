import atexit
import datetime
import fcntl
import json
import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
from collections import Counter
from multiprocessing import Process
from pathlib import Path

import pytest

from unit.check.check_prerequisites import check_prerequisites
from unit.check.discover_available import discover_available
from unit.http import HTTP1
from unit.log import Log
from unit.log import print_log_on_assert
from unit.option import option
from unit import port as port_map
from unit.status import Status
from unit.utils import check_findmnt
from unit.utils import public_dir
from unit.utils import waitforfiles
from unit.utils import waitforunmount


def pytest_addoption(parser):
    parser.addoption(
        "--detailed",
        default=False,
        action="store_true",
        help="Detailed output for tests",
    )
    parser.addoption(
        "--print-log",
        default=False,
        action="store_true",
        help="Print unit.log to stdout in case of errors",
    )
    parser.addoption(
        "--save-log",
        default=False,
        action="store_true",
        help="Save unit.log after the test execution",
    )
    parser.addoption(
        "--unsafe",
        default=False,
        action="store_true",
        help="Run unsafe tests",
    )
    parser.addoption(
        "--user",
        type=str,
        help="Default user for non-privileged processes of unitd",
    )
    parser.addoption(
        "--fds-threshold",
        type=int,
        default=0,
        help="File descriptors threshold",
    )
    parser.addoption(
        "--restart",
        default=False,
        action="store_true",
        help="Force Unit to restart after every test",
    )
    parser.addoption(
        "--port",
        type=int,
        default=None,
        help="Base TCP port for the suite.  The historical literals are "
        "translated onto it (see unit/port.py), so concurrent runs can each "
        "own a private band.  Default: UNIT_TEST_PORT, else 8080",
    )
    # 300 s sits between two limits.  Below it, the slowest tests that
    # pass.  By work: the Autobahn 9.x case with --unsafe, 10.2 s on a
    # release build, so 300 s leaves a factor of 29 for an emulated
    # builder.  By the clock: test/test_proxy_header_timeout.py, about
    # 121 s, of which 120 s are two proxy timeouts that a slow builder
    # does not stretch.  It is also above faulthandler_timeout in
    # pytest.ini, so the stack dump at 150 s comes first.  Above it, the
    # step that runs pytest in
    # .github/workflows/build-test.yml, with timeout-minutes 20, that is
    # 1200 s.  That cap covers the whole run, so a hang costs a step its
    # normal time plus this limit, and the step has to finish before the
    # cap kills the report.
    parser.addoption(
        "--test-timeout",
        type=int,
        default=300,
        help="Fail a test that runs longer than this many seconds; 0 is off",
    )


unit_instance = {}
_processes = []
# Every unitd process-group id (== leader pid, see start_new_session in
# unit_run) we have spawned this session, mapped to its temp dir so BOTH kill
# contracts — the in-memory id and the on-disk unitd.pgid file — can be
# retired together once the group is confirmed gone.  Reaped best-effort at
# interpreter exit so an error path that bypassed unit_stop can never leak a
# unitd tree.
_pgids = {}
# Temp dirs that _recover_unit() left behind on purpose: the unitd group
# survived SIGKILL, or a mount under the dir is still busy.  Session
# shutdown must not remove them either.
_retained_temp_dirs = set()
_fds_info = {
    'main': {'fds': 0, 'kinds': {}, 'skip': False},
    'router': {
        'name': 'unit: router',
        'pid': -1,
        'fds': 0,
        'kinds': {},
        'skip': False,
    },
    'controller': {
        'name': 'unit: controller',
        'pid': -1,
        'fds': 0,
        'kinds': {},
        'skip': False,
    },
}
http = HTTP1()
is_findmnt = check_findmnt()


def pytest_configure(config):
    option.config = config.option

    # Before anything resolves a port: the session base is set here and only
    # here, and it has to be live before the fixtures below start unitd.  A
    # bad base (out of range, or one whose bands collide) exits the session
    # rather than letting every listener land somewhere unintended.
    # --port wins.  An empty UNIT_TEST_PORT (sudo env X="${X:-}") is unset.
    base = config.option.port

    if base is None:
        base = os.environ.get('UNIT_TEST_PORT') or port_map.MIN_BASE

    try:
        port_map.set_base(base)

    except ValueError as err:
        raise pytest.UsageError(f'--port or UNIT_TEST_PORT: {err}') from None

    option.detailed = config.option.detailed
    option.fds_threshold = config.option.fds_threshold
    option.print_log = config.option.print_log
    option.save_log = config.option.save_log
    option.unsafe = config.option.unsafe
    option.user = config.option.user
    option.restart = config.option.restart
    option.test_timeout = config.option.test_timeout

    option.generated_tests = {}
    option.current_dir = os.path.abspath(
        os.path.join(os.path.dirname(__file__), os.pardir)
    )
    option.test_dir = f'{option.current_dir}/test'

    option.cache_dir = tempfile.mkdtemp(prefix='unit-test-cache-')
    public_dir(option.cache_dir)

    # set stdout to non-blocking

    if option.detailed or option.print_log:
        fcntl.fcntl(sys.stdout.fileno(), fcntl.F_SETFL, 0)


def pytest_generate_tests(metafunc):
    module = metafunc.module
    if (
        not hasattr(module, 'client')
        or not hasattr(module.client, 'application_type')
        or module.client.application_type is None
        or module.client.application_type == 'external'
    ):
        return

    app_type = module.client.application_type

    def generate_tests(versions):
        if not versions:
            pytest.skip('no available module versions')

        metafunc.fixturenames.append('tmp_ct')
        metafunc.parametrize('tmp_ct', versions)

        for version in versions:
            option.generated_tests[
                f'{metafunc.function.__name__} [{version}]'
            ] = f'{app_type} {version}'

    # take available module from option and generate tests for each version

    available_modules = option.available['modules']

    for module, version in metafunc.module.prerequisites['modules'].items():
        if module in available_modules and available_modules[module]:
            available_versions = available_modules[module]

            if version == 'all':
                generate_tests(available_versions)

            elif version == 'any':
                option.generated_tests[
                    metafunc.function.__name__
                ] = f'{app_type} {available_versions[0]}'
            elif callable(version):
                generate_tests(list(filter(version, available_versions)))

            else:
                raise ValueError(
                    f'''
Unexpected prerequisite version "{version}" for module "{module}".
'all', 'any' or callable expected.'''
                )


def pytest_sessionstart():
    unit = unit_run()

    discover_available(unit)

    _clear_conf()

    unit_stop()

    Log.check_alerts()

    if not option.restart:
        _clear_temp_dir()
    elif not option.save_log:
        shutil.rmtree(unit['temp_dir'])


@pytest.hookimpl(tryfirst=True, hookwrapper=True)
def pytest_runtest_makereport(item):
    # execute all other hooks to obtain the report object
    outcome = yield
    rep = outcome.get_result()

    # set a report attribute for each phase of a call, which can
    # be "setup", "call", "teardown"

    setattr(item, f'rep_{rep.when}', rep)

    # A deadline that fired in teardown and was caught there leaves the
    # teardown report passed.  Fail it here, once: a raise that escaped
    # has already failed the report.
    expired = getattr(item, 'deadline_teardown_expired', None)

    if rep.when == 'teardown' and expired and rep.passed:
        rep.outcome = 'failed'
        rep.longrepr = f'{expired}  A teardown caught the failure.'


@pytest.fixture(scope='module', autouse=True)
def check_prerequisites_module(request):
    if hasattr(request.module, 'prerequisites'):
        check_prerequisites(request.module.prerequisites)


# How long the deadline waits before it raises again, once it has expired
# and the raise was caught.  Past the deadline every further second is time
# the run already decided not to spend, so this is short: it drains a retry
# loop quickly and breaks a stop() that hangs.
REARM_SECONDS = 1


def timeout_plugin_active(config):
    # pytest-timeout takes its limit from --timeout, then PYTEST_TIMEOUT,
    # then the "timeout" ini option.  Look in the same places.
    if not config.pluginmanager.hasplugin('timeout'):
        return False

    for value in (
        config.getoption('timeout'),
        os.environ.get('PYTEST_TIMEOUT'),
        config.getini('timeout'),
    ):
        if value not in (None, ''):
            return float(value) > 0

    return False


# True while the deadline fixture below owns SIGALRM.  pytest-timeout uses
# SIGALRM too when it is active, and _recover_unit() must not cancel that.
_deadline_alarm = []


@pytest.fixture
def deadline(request):
    # Limits the whole test, with the start and stop of unitd in run().
    # A blocked socket call has no other limit.  pytest-timeout, when it is
    # installed and enabled, uses SIGALRM too, so this guard steps aside.
    seconds = option.test_timeout

    if seconds <= 0 or timeout_plugin_active(request.config):
        yield
        return

    message = f'The test ran longer than {seconds} s.'
    expired = []
    in_body = []

    def expire(signum, frame):
        expired.append(True)

        # The call report exists as soon as the test body has returned or
        # raised.  While it is absent, the deadline fired inside setup or
        # the body, and a raise the body swallows would leave the test
        # green.  Record that for the teardown check below.  A fire after
        # it, in run()'s teardown, raises out of that teardown and reports
        # itself, so it must not be reported a second time.
        if getattr(request.node, 'rep_call', None) is None:
            in_body.append(True)
        else:
            # In teardown, a cleanup may catch the raise too.  The
            # makereport hook fails the teardown report if it passed.
            request.node.deadline_teardown_expired = message

        # pytest.fail() raises a BaseException, and test code does catch
        # that: _reload_and_poll_mounts() in test_go_isolation.py has an
        # "except BaseException" around every request.  A caught failure
        # would leave this one-shot alarm spent and the test running with
        # no limit again, which is the hang this guard is here to stop.
        # So re-arm, to interrupt the next wait as well, and record the
        # expiry, so that teardown below fails a test that swallowed
        # every raise and would otherwise finish green.
        signal.alarm(REARM_SECONDS)

        pytest.fail(message)

    handler = signal.signal(signal.SIGALRM, expire)
    signal.alarm(seconds)
    _deadline_alarm.append(True)

    try:
        yield
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, handler)
        _deadline_alarm.clear()

        # Report only a deadline the test body swallowed, so the test
        # cannot finish green.  A hang in setup leaves no call report, and
        # a hang in run()'s teardown leaves a report that passed: both
        # already raise out of their own phase.  Reporting those here
        # would add a second failure for one hang, and would say the test
        # caught a failure it never saw.
        report = getattr(request.node, 'rep_call', None)

        if expired and in_body and report is not None and not report.failed:
            pytest.fail(f'{message}  The test caught the failure.')


@pytest.fixture(autouse=True)
def run(request, deadline):
    unit = unit_run()

    option.skip_alerts = [
        r'read signalfd\(4\) failed',
        r'sendmsg.+failed',
        r'recvmsg.+failed',
    ]

    _fds_info['main']['skip'] = False
    _fds_info['router']['skip'] = False
    _fds_info['controller']['skip'] = False

    # Re-capture baseline immediately before the test body runs so that any
    # lazy initialization (e.g. OTel tokio runtime) that occurred after
    # unit_run() captured the initial baseline is not counted as a leak.
    if not option.restart:
        _fd_baseline(_fds_info['main'], unit_instance['pid'])
        router = _fds_info['router']
        _fd_baseline(router, router['pid'])
        controller = _fds_info['controller']
        _fd_baseline(controller, controller['pid'])

    yield

    # stop unit

    error_stop_unit = unit_stop()
    error_stop_processes = stop_processes()

    # prepare log

    log = Log.read_new(last=option.restart)

    if not option.save_log and option.restart:
        shutil.rmtree(unit['temp_dir'])
        Log.set_pos(0)
        Log.earlier.clear()

    # The checks below are the ones that see unitd itself.  When one of
    # them fails or is interrupted (a leftover process, an fd leak, the
    # deadline), the shared unitd may carry the fault into every later
    # test.  So stop that unitd and let the next test start a fresh one.
    try:
        # clean temp_dir before the next test

        if not option.restart:
            _clear_conf(log=log)

            # Workers must be gone before their files are.  _clear_conf()
            # returns on the controller's ack, but the router quits workers
            # asynchronously, and a java one still in scanClasses() keeps
            # reading temp_dir.  Only wait here: the identity asserts belong
            # after _check_fds(), which is what refreshes the router/
            # controller pids a respawn test has changed.  When this wait
            # ran out, a process outlived the test: report that now, as the
            # cause.  The fd leak it holds would only wait and hide it.
            procs = _wait_for_processes()
            if len(procs) > 3:
                _check_processes(procs)

            _clear_temp_dir()

        # check descriptors

        _check_fds(log=log)

        # check processes id's and amount

        _check_processes()

    except BaseException as failure:
        # The failure above is the report.  A recovery that fails too must
        # not replace it.  It may remove the logs, so read them first, and
        # print them after it, when nothing is left to clean up.  The
        # deadline must not interrupt this, see _recover_unit().
        if _deadline_alarm:
            signal.alarm(0)

        # Under --restart without --save-log the files are gone already:
        # print what was read.
        read_before = len(log)
        if option.save_log or not option.restart:
            try:
                log += Log.read_new(last=option.restart)
            except Exception as err:
                print(f'\nlog not read: {err!r}', file=sys.stderr)

        try:
            log += _recover_unit()
        except Exception as err:
            print(
                f'\nrecovery after teardown failed: {err!r}', file=sys.stderr
            )

        # print_log_on_assert has printed, for a check which it wraps, what
        # was read before: then only the lines since are left.
        if getattr(failure, 'log_printed', False):
            log = log[read_before:]

        if log:
            try:
                Log.print_log(log)
            except Exception as err:
                print(f'\nlog not printed: {err!r}', file=sys.stderr)

        raise

    # Teardown logs too, after the snapshot at the top of this fixture, so
    # read again or those lines are charged to the next test.  Not under
    # --restart: it stops unitd and may have deleted the log with temp_dir.

    if not option.restart:
        log += Log.read_new(last=True)

    # print unit.log in case of error

    if hasattr(request.node, 'rep_call') and request.node.rep_call.failed:
        Log.print_log(log)

    if error_stop_unit or error_stop_processes:
        Log.print_log(log)

    # check unit.log for errors

    assert error_stop_unit is None, 'stop unit'
    assert error_stop_processes is None, 'stop processes'

    Log.check_alerts(log=log)


def _write_pgid(temp_dir, pgid):
    # The pgid file on disk is the contract external sweepers (the D4 wrapper)
    # consume to reap a unitd tree orphaned by a hard-killed runner.  Written
    # eagerly at spawn, before we risk a startup timeout.
    try:
        Path(f'{temp_dir}/unitd.pgid').write_text(f'{pgid}\n', encoding='utf-8')
    except OSError:
        pass


def _register_pgid(pgid, temp_dir=None):
    if pgid and pgid > 1:
        _pgids[pgid] = temp_dir


def _forget_pgid(p, pgid):
    # Retire BOTH kill contracts for a pgid once its tree is confirmed gone:
    # the in-memory id (the kernel reuses pid/pgid numbers, and sweeping a
    # stale entry at interpreter exit could TERM/KILL an unrelated process
    # group) and the on-disk unitd.pgid file (--save-log and aborted runs
    # retain temp dirs, and external sweepers are documented to consume it).
    if pgid and not _group_alive(p, pgid):
        temp_dir = _pgids.pop(pgid, None)

        if temp_dir is not None:
            try:
                Path(f'{temp_dir}/unitd.pgid').unlink(missing_ok=True)
            except OSError:
                pass


def _signal_group(pgid, sig):
    # Guard hard: never signal group 0 (our OWN process group) or a
    # negative/empty/reserved id.  With start_new_session the leader pid equals
    # the group id, so this is always a group we created — never the pytest
    # runner's group and never an unrelated unitd on the box.
    if not pgid or pgid <= 1:
        return
    try:
        os.killpg(pgid, sig)
    except (ProcessLookupError, PermissionError):
        pass


def _group_alive(p, pgid):
    # True only if a NON-zombie process still remains in the group.  Our group
    # leader is a direct child (Popen), so once signalled it lingers as a zombie
    # until reaped; reap it via poll() first, and skip any 'Z' state below, so a
    # zombie never keeps the group looking alive forever.
    if p is not None:
        p.poll()

    if not pgid or pgid <= 1:
        return False

    # Portable fast path first: signal 0 probes group membership on every
    # POSIX platform the suite supports.  ESRCH == nothing left at all.
    try:
        os.killpg(pgid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        # someone in the group is alive but not ours to signal — treat as
        # alive; the ladder's killpg will hit the same wall and time out
        return True

    # killpg(0) succeeds even when only zombies remain (they are still group
    # members), so on Linux refine via /proc to avoid waiting a full ladder
    # timeout on an already-dead tree.  No subprocess per 0.2 s poll tick
    # (this loop exists for slow builders), and no pgrep failed-vs-empty
    # ambiguity.
    try:
        entries = os.listdir('/proc')
    except OSError:
        # No procfs (macOS, some BSD setups): killpg succeeded, so report
        # alive.  Worst case is a zombie-only group riding out one ladder
        # timeout; our own leader zombie is already reaped by poll() above.
        return True

    for entry in entries:
        if not entry.isdigit():
            continue
        try:
            stat = Path(f'/proc/{entry}/stat').read_text(
                encoding='utf-8', errors='ignore'
            )
            # comm (field 2) may contain spaces and ')'; parse from the
            # LAST ')'.  After it: state, ppid, pgrp, ...
            fields = stat[stat.rfind(')') + 1 :].split()
            if int(fields[2]) == pgid and not fields[0].startswith('Z'):
                return True
        except FileNotFoundError:
            # vanished between listdir and read: a routine race, keep going
            continue
        except (OSError, IndexError, ValueError):
            # unrecognized procfs layout (non-Linux): trust the killpg verdict
            return True

    return False


def _reap_group(p, pgid, timeout):
    # Escalation ladder scoped to a process group WE created (pgid == leader
    # pid): SIGTERM the group, poll up to `timeout` s, then SIGKILL the group.
    # Keyed on the GROUP, not the main pid, so it reaps the router/controller/
    # app workers even when main is already dead but its children survive.
    if not pgid or pgid <= 1:
        return

    if not _group_alive(p, pgid):
        return

    _signal_group(pgid, signal.SIGTERM)

    deadline = time.time() + timeout
    while time.time() < deadline:
        if not _group_alive(p, pgid):
            return
        time.sleep(0.2)

    _signal_group(pgid, signal.SIGKILL)

    deadline = time.time() + 5
    while time.time() < deadline:
        if not _group_alive(p, pgid):
            return
        time.sleep(0.2)


# The reap handlers below must run ONLY in the pytest runner itself: with the
# fork start method (the multiprocessing default on Linux through 3.13) the
# helper children spawned by run_process inherit both the SIGTERM disposition
# and _pgids, and stop_processes terminates those helpers with SIGTERM — a
# helper running the sweep would TERM/KILL the still-active Unit tree
# mid-session.
_main_pid = os.getpid()


@atexit.register
def _reap_all_pgids():
    # Best-effort safety net for any group we spawned that is somehow still
    # alive at interpreter exit (an exception path that bypassed unit_stop).
    # NOTE: a SIGBUS/SIGKILL of the runner itself defeats every in-process
    # handler — external containment is the D4 wrapper's job — but the
    # <temp_dir>/unitd.pgid file left on disk is the contract those external
    # sweepers consume.
    if os.getpid() != _main_pid:
        return
    for pgid in list(_pgids):
        try:
            _reap_group(None, pgid, timeout=3)
        except Exception:
            pass
        # Retire the on-disk kill contract too: this safety net runs exactly
        # in the aborted-session cases where temp dirs stay behind, and a
        # stale unitd.pgid there could point an external sweeper at a reused
        # process group.
        _forget_pgid(None, pgid)


def _sigterm_reap(signum, frame):
    # SIGTERM does not run atexit handlers, so drive the same best-effort reap
    # here, then restore the default disposition and re-raise so the runner
    # still dies from the signal.  SIGINT is already covered by pytest's
    # KeyboardInterrupt path (see unit_stop).  Forked children re-raise
    # without reaping (see _main_pid above).
    if os.getpid() == _main_pid:
        _reap_all_pgids()
    signal.signal(signal.SIGTERM, signal.SIG_DFL)
    os.kill(os.getpid(), signal.SIGTERM)


# Install once at import, and only if nothing else already owns SIGTERM, so we
# never stomp a host harness's handler.
if signal.getsignal(signal.SIGTERM) in (signal.SIG_DFL, None):
    signal.signal(signal.SIGTERM, _sigterm_reap)


def unit_run(state_dir=None):
    global unit_instance

    if not option.restart and 'unitd' in unit_instance:
        return unit_instance

    builddir = f'{option.current_dir}/build'
    libdir = f'{builddir}/lib'
    modulesdir = f'{libdir}/unit/modules'
    sbindir = f'{builddir}/sbin'
    unitd = f'{sbindir}/unitd'

    if not Path(unitd).is_file():
        sys.exit('Could not find unit')

    temporary_dir = tempfile.mkdtemp(prefix='unit-test-')
    option.temp_dir = temporary_dir
    Log.temp_dirs.append(temporary_dir)
    public_dir(temporary_dir)

    # Every start gets a fresh temp dir and therefore a fresh, empty
    # unit.log, so the read offsets recorded against the previous one are
    # meaningless here.  Teardown saves that offset unconditionally and only
    # resets it when it removes the temp dir, which --save-log stops it from
    # doing: without this, a --save-log --restart run seeks each test's reads
    # to the size of the PREVIOUS test's log.  Everything log-based then sees
    # a tail slice or nothing at all -- Log.wait_for_record misses records
    # that are present, and, worse silently, the teardown Log.check_alerts()
    # and _check_fds() stop examining most of what they are given.
    Log.pos.clear()
    Log.earlier.clear()

    if oct(stat.S_IMODE(Path(builddir).stat().st_mode)) != '0o777':
        public_dir(builddir)

    statedir = f'{temporary_dir}/state' if state_dir is None else state_dir
    Path(statedir).mkdir(exist_ok=True)

    control_sock = f'{temporary_dir}/control.unit.sock'

    unitd_args = [
        unitd,
        '--no-daemon',
        '--modulesdir',
        modulesdir,
        '--statedir',
        statedir,
        '--pid',
        f'{temporary_dir}/unit.pid',
        '--log',
        f'{temporary_dir}/unit.log',
        '--control',
        f'unix:{temporary_dir}/control.unit.sock',
        '--tmpdir',
        temporary_dir,
    ]

    if option.user:
        unitd_args.extend(['--user', option.user])

    with open(f'{temporary_dir}/unit.log', 'w', encoding='utf-8') as log:
        # start_new_session=True makes the child a session/process-group leader,
        # so its pgid == pid and the whole unitd family (main, controller,
        # router, app workers) shares one group we can signal as a unit — and
        # which can never be confused with the pytest runner's own group or an
        # unrelated unitd already running on the box.
        # UNIT_PYTHONHOME pins the embedded interpreter's stdlib to the
        # prefix unit's python module was built against.  It cannot be passed
        # as PYTHONHOME from outside: unitd inherits this process's
        # environment, and PYTHONHOME here would also rebind pytest's own
        # interpreter, dropping dist-packages (where pytest itself lives) from
        # its sys.path.  Needed when unit is built against a non-system
        # interpreter whose minor version matches the system one, because
        # CPython then resolves its prefix by finding "python3" on PATH.
        unitd_env = os.environ.copy()
        pythonhome = unitd_env.pop('UNIT_PYTHONHOME', None)
        if pythonhome:
            unitd_env['PYTHONHOME'] = pythonhome

        p = subprocess.Popen(
            unitd_args, stderr=log, start_new_session=True, env=unitd_env
        )
        unit_instance['process'] = p

    # Record the group id (== leader pid) immediately, on disk and in-memory,
    # before we risk a startup timeout below.
    unit_instance['pgid'] = p.pid
    _register_pgid(p.pid, temporary_dir)
    _write_pgid(temporary_dir, p.pid)

    # Start budget is env-tunable for slow/32-bit builders; the default of 5 s
    # (waitforfiles counts in 0.1 s steps) preserves the previous behavior.
    start_timeout = int(os.environ.get('UNIT_TEST_START_TIMEOUT', 5))
    if not waitforfiles(control_sock, timeout=start_timeout * 10):
        # Reap the group we just spawned before bailing: a unitd that never
        # opened its control socket would otherwise leak its whole tree.
        _reap_group(p, p.pid, timeout=5)
        Log.print_log()
        sys.exit('Could not start unit')

    unit_instance['temp_dir'] = temporary_dir
    unit_instance['control_sock'] = control_sock
    unit_instance['unitd'] = unitd

    # The control socket is set up in nxt_runtime_conf_init(), before
    # nxt_runtime_pid_file_create() writes unit.pid.  Under load the file
    # is missing, or opened with O_TRUNC and still empty, when the socket
    # appears.  Unit ends the pid with a newline: wait for it.
    pid_file = Path(f'{temporary_dir}/unit.pid')
    pid_end = time.monotonic() + start_timeout
    pid = ''

    while True:
        try:
            pid = pid_file.read_text(encoding='utf-8')
        except FileNotFoundError:
            pid = ''

        if pid.endswith('\n') and pid.strip().isdigit():
            break

        if time.monotonic() >= pid_end:
            _reap_group(p, p.pid, timeout=5)
            Log.print_log()
            sys.exit(f'Could not read the pid of unit from {pid_file}')

        time.sleep(0.1)

    unit_instance['pid'] = pid.rstrip()

    if state_dir is None:
        _clear_conf()

    _fd_baseline(_fds_info['main'], unit_instance['pid'])

    router = _fds_info['router']
    router['pid'] = pid_by_name(router['name'])
    _fd_baseline(router, router['pid'])

    controller = _fds_info['controller']
    controller['pid'] = pid_by_name(controller['name'])
    _fd_baseline(controller, controller['pid'])

    Status._check_zeros()

    return unit_instance


def unit_stop():
    if not option.restart:
        return

    # Startup may have failed before the process/pid were recorded; nothing to
    # stop then, and reads of unit_instance['pid'] must not KeyError.
    p = unit_instance.get('process')
    if p is None:
        return

    pgid = unit_instance.get('pgid')
    main_pid = unit_instance.get('pid')

    # check zombies (only once startup got far enough to record the main pid)

    if main_pid is not None:
        # A child that just exited can briefly remain a zombie until main reaps
        # it; under load (notably sanitizer builds) that window can outlast a
        # single sample and flake this check.  Poll so a transient
        # reap-in-progress is not mistaken for a genuinely leaked zombie -- a
        # real leak persists, a reap race clears within a few ms.  Sample after
        # each sleep (including the last one) so a reap that lands in the final
        # interval is still observed before the assertion.
        z_ppids = []
        for i in range(41):
            if i:
                time.sleep(0.05)
            out = subprocess.check_output(
                ['ps', 'ax', '-o', 'state', '-o', 'ppid']
            ).decode()
            z_ppids = re.findall(r'Z\s*(\d+)', out)
            if main_pid not in z_ppids:
                break
        assert main_pid not in z_ppids, 'no zombies'

    # terminate unit

    if p.poll() is not None:
        # Main already exited — make sure no group member (router, controller,
        # app worker) lingers behind it.
        _reap_group(p, pgid, timeout=5)
        _forget_pgid(p, pgid)
        return

    # Graceful shutdown first: SIGQUIT asks main to quit cleanly and reap its
    # own children.  STOP_TIMEOUT is env-tunable because a slow or 32-bit CI
    # box can take far longer than the 15 s default to drain — set
    # UNIT_TEST_STOP_TIMEOUT=60 (or more) there.
    stop_timeout = int(os.environ.get('UNIT_TEST_STOP_TIMEOUT', 15))

    p.send_signal(signal.SIGQUIT)

    try:
        retcode = p.wait(stop_timeout)
        if retcode:
            # Abnormal graceful shutdown can leave router/controller/app
            # workers behind in the group; reap them before reporting.
            _reap_group(p, pgid, timeout=5)
            _forget_pgid(p, pgid)
            return f'Child process terminated with code {retcode}'

    except KeyboardInterrupt:
        # Ctrl-C mid-shutdown: reap the whole group before re-raising so we
        # never leak the unitd tree.
        _reap_group(p, pgid, timeout=5)
        _forget_pgid(p, pgid)
        raise

    except subprocess.TimeoutExpired:
        # Graceful quit overran STOP_TIMEOUT: escalate to the process GROUP
        # (SIGTERM, then SIGKILL) so the router/controller/app workers die even
        # when main itself is wedged.  A successful forced reap is still an
        # ERROR: SIGQUIT not completing in time is a graceful-shutdown hang
        # (a real bug class), and returning success here would mask it.
        _reap_group(p, pgid, timeout=5)
        if _group_alive(p, pgid):
            return 'Could not terminate unit'
        _forget_pgid(p, pgid)
        return (
            f'Unit did not exit within {stop_timeout}s after SIGQUIT '
            '(process group reaped forcibly)'
        )

    # A clean master exit does not prove the group is empty: a router/
    # controller/app worker can outlive it and would silently survive into
    # the next test (reparented, so _check_processes' ppid filter misses it).
    # _reap_group is a no-op when the group is already gone.
    _reap_group(p, pgid, timeout=5)
    _forget_pgid(p, pgid)


@print_log_on_assert
def _clear_conf(*, log=None):
    sock = unit_instance['control_sock']

    resp = http.put(
        url='/config',
        sock_type='unix',
        addr=sock,
        body=json.dumps({"listeners": {}, "applications": {}}),
    )['body']

    assert 'success' in resp, 'clear conf'

    def get(url):
        return http.get(url=url, sock_type='unix', addr=sock)['body']

    def delete(url):
        return http.delete(url=url, sock_type='unix', addr=sock)['body']

    if (
        'openssl' in option.available['modules']
        and option.available['modules']['openssl']
    ):
        try:
            certs = json.loads(get('/certificates')).keys()

        except json.JSONDecodeError:
            pytest.fail("Can't parse certificates list.")

        for cert in certs:
            assert 'success' in delete(f'/certificates/{cert}'), 'delete cert'

    if (
        'njs' in option.available['modules']
        and option.available['modules']['njs']
    ):
        try:
            scripts = json.loads(get('/js_modules')).keys()

        except json.JSONDecodeError:
            pytest.fail("Can't parse njs modules list.")

        for script in scripts:
            assert 'success' in delete(f'/js_modules/{script}'), 'delete script'


def _clear_temp_dir():
    temporary_dir = unit_instance['temp_dir']

    if is_findmnt and not waitforunmount(temporary_dir, timeout=600):
        Log.print_log()
        sys.exit(f'Could not unmount filesystems in tmpdir ({temporary_dir}).')

    for item in Path(temporary_dir).iterdir():
        if item.name not in [
            'control.unit.sock',
            'state',
            'unit.pid',
            'unit.log',
            # the on-disk pgid contract for external sweepers; deleting it
            # would leave a hard-killed runner's orphan tree unidentifiable
            'unitd.pgid',
        ] and not item.name.startswith(
            'unit.log.'  # the earlier parts of a log which a test reopened
        ):

            public_dir(item)

            if item.is_file() or stat.S_ISSOCK(item.stat().st_mode):
                item.unlink()
            else:
                for _ in range(10):
                    try:
                        shutil.rmtree(item)
                        break
                    except OSError as err:
                        # OSError: [Errno 16] Device or resource busy
                        # OSError: [Errno 39] Directory not empty
                        if err.errno not in [16, 39]:
                            raise
                        time.sleep(1)


# How long teardown waits for the app processes of a test to exit.
# Wall time, not a count of polls: one "ps" can take most of a second on
# an emulated builder.
PROCESS_WAIT_SECONDS = int(os.environ.get('UNIT_TEST_PROCESS_TIMEOUT', 60))


def _unit_processes():
    main_pid = unit_instance['pid']

    out = (
        subprocess.check_output(
            ['ps', '-ax', '-o', 'pid', '-o', 'ppid', '-o', 'command']
        )
        .decode()
        .splitlines()
    )
    # match only the pid/ppid columns; a substring match against the
    # whole line can catch unrelated processes whose arguments contain
    # the same number (e.g. agetty's baud rates vs. pid 9600)
    return [l for l in out if main_pid in l.split()[:2]]


def _wait_for_processes(timeout=None):
    if timeout is None:
        timeout = PROCESS_WAIT_SECONDS

    end = time.monotonic() + timeout

    while True:
        out = _unit_processes()

        if len(out) <= 3 or time.monotonic() >= end:
            return out

        time.sleep(0.1)


def _processes_message(text, out):
    lines = '\n'.join(f'    {l.strip()}' for l in out)
    return f'{text}; {len(out)} left:\n{lines}'


def _check_processes(out=None):
    router_pid = _fds_info['router']['pid']
    controller_pid = _fds_info['controller']['pid']
    main_pid = unit_instance['pid']

    if out is None:
        out = _wait_for_processes()

    if option.restart:
        assert len(out) == 0, _processes_message('all terminated', out)
        return

    # More than three means the wait ran out; fewer returns at once.
    waited = f' after {PROCESS_WAIT_SECONDS} s' if len(out) > 3 else ''

    assert len(out) == 3, _processes_message(
        f'main, router, and controller expected{waited}', out
    )

    rest = [l for l in out if 'unit: main' not in l]
    assert len(rest) == 2, _processes_message('one main', out)

    rest = [
        l
        for l in rest
        if re.search(fr'{router_pid}\s+{main_pid}.*unit: router', l) is None
    ]
    assert len(rest) == 1, _processes_message('one router', out)

    rest = [
        l
        for l in rest
        if re.search(fr'{controller_pid}\s+{main_pid}.*unit: controller', l)
        is None
    ]
    assert len(rest) == 0, _processes_message('one controller', out)


def _recover_unit():
    # Called when a teardown check of the shared unitd failed.  Kill its
    # whole process group, so no leftover worker outlives it, and forget
    # it: the next unit_run() starts a fresh unitd in a new temp dir.
    # Under --restart, unit_stop() has already reaped the group; only a
    # process that left it can remain, and that is reported, not hunted.
    #
    # The deadline re-arms SIGALRM every second once it has fired.  Its
    # own teardown cancels the alarm after this one; cancel it now, or it
    # interrupts the reap below.  A pytest-timeout alarm is not ours.
    if _deadline_alarm:
        signal.alarm(0)

    p = unit_instance.get('process')
    pgid = unit_instance.get('pgid')

    if p is None or option.restart:
        return ''

    _reap_group(p, pgid, timeout=1)
    _forget_pgid(p, pgid)

    # What unitd logged while it was stopped.  Read it now: the files go.
    try:
        late = Log.read_new(last=True)
    except Exception as err:
        late = ''
        print(f'\nlog not read: {err!r}', file=sys.stderr)

    temp_dir = unit_instance.get('temp_dir')
    unit_instance.clear()

    # A group that survived SIGKILL keeps its temp dir: _forget_pgid() kept
    # its unitd.pgid file there for an external sweeper.
    if _group_alive(p, pgid):
        print(
            f'\nteardown failed: unitd group {pgid} survived SIGKILL; '
            f'kept {temp_dir}, the next test starts a new unitd',
            file=sys.stderr,
        )
        _retained_temp_dirs.add(temp_dir)
        return late

    print(
        f'\nteardown failed: unitd {pgid} killed, the next test starts '
        'a new one',
        file=sys.stderr,
    )

    if temp_dir is None or option.save_log:
        return late

    # A mount that is still there would let rmtree() reach outside the
    # temp dir.  Leave the dir behind then.
    if is_findmnt and not waitforunmount(temp_dir, timeout=50):
        print(f'kept {temp_dir}: still mounted', file=sys.stderr)
        _retained_temp_dirs.add(temp_dir)
        return late

    try:
        public_dir(temp_dir)
    except OSError:
        pass

    shutil.rmtree(temp_dir, ignore_errors=True)

    return late


@print_log_on_assert
def _check_fds(*, log=None):
    def waitforfds(pid, base):
        # The count and the descriptor kinds come from one listing, so the
        # "+N fds" of a leak message matches the kinds that it names.
        for _ in range(600):
            sample = _fd_targets(pid)
            count = sample[0] if sample is not None else _count_fds(pid)
            fds_diff = count - base

            if fds_diff <= option.fds_threshold:
                break

            time.sleep(0.1)

        return fds_diff, sample[1] if sample is not None else []

    # The three processes share one network namespace: read its socket
    # tables once per check.
    tables = {}

    ps = _fds_info['main']
    if not ps['skip']:
        fds_diff, targets = waitforfds(unit_instance['pid'], ps['fds'])
        ps['fds'] += fds_diff
        before, ps['kinds'] = ps['kinds'], _fd_kinds(
            unit_instance['pid'], tables, targets
        )

        assert fds_diff <= option.fds_threshold, _fd_leak(
            'main process', fds_diff, before, ps['kinds']
        )

    else:
        _fd_baseline(ps, unit_instance['pid'], tables)

    for name in ['controller', 'router']:
        ps = _fds_info[name]
        ps_pid = ps['pid']
        ps['pid'] = pid_by_name(ps['name'])

        if not ps['skip']:
            fds_diff, targets = waitforfds(ps['pid'], ps['fds'])
            ps['fds'] += fds_diff
            before, ps['kinds'] = ps['kinds'], _fd_kinds(
                ps['pid'], tables, targets
            )

            if not option.restart:
                assert ps['pid'] == ps_pid, f'same pid {name}'

            assert fds_diff <= option.fds_threshold, _fd_leak(
                name, fds_diff, before, ps['kinds']
            )

        else:
            _fd_baseline(ps, ps['pid'], tables)


def _fd_baseline(ps, pid, tables=None):
    sample = _fd_targets(pid)

    if sample is None:
        ps['fds'] = _count_fds(pid)
        ps['kinds'] = Counter()
        return

    ps['fds'], targets = sample
    ps['kinds'] = _fd_kinds(pid, tables, targets)


_TCP_STATES = {
    '01': 'established',
    '02': 'syn-sent',
    '03': 'syn-recv',
    '04': 'fin-wait1',
    '05': 'fin-wait2',
    '06': 'time-wait',
    '07': 'close',
    '08': 'close-wait',
    '09': 'last-ack',
    '0A': 'listen',
    '0B': 'closing',
    '0C': 'new-syn-recv',
}


def _parse_socket_table(proto, text):
    """Map socket inodes to names from the decoded text of /proc/net/<proto>."""
    names = {}

    for line in text.splitlines()[1:]:
        # The last unix column is the path, and it can hold spaces.
        f = line.split(maxsplit=7 if proto == 'unix' else -1)

        if proto == 'unix':
            if len(f) < 7:
                continue
            path = f[7] if len(f) > 7 else ''
            if re.fullmatch(r'@[0-9a-f]{5}', path):
                path = '@autobind'
            names[f[6]] = f'unix:{path}' if path else 'unix'

        elif len(f) > 9:
            if proto.startswith('tcp'):
                name = f'{proto} {_TCP_STATES.get(f[3], f[3])}'
            else:
                name = proto
            names[f[9]] = name

    return names


def _socket_names(pid, tables=None):
    # tables caches the parsed result by network namespace.
    try:
        key = os.readlink(f'/proc/{pid}/ns/net')
    except OSError:
        key = None

    if tables is not None and key is not None and key in tables:
        return tables[key]

    names = {}

    for proto in ('tcp', 'tcp6', 'udp', 'udp6', 'netlink', 'unix'):
        try:
            text = (
                Path(f'/proc/{pid}/net/{proto}')
                .read_bytes()
                .decode('utf-8', 'backslashreplace')
            )
        except OSError:
            continue

        names.update(_parse_socket_table(proto, text))

    if tables is not None and key is not None:
        tables[key] = names

    return names


def _fd_kind(target, sockets):
    if target.startswith('socket:'):
        return sockets.get(target[len('socket:') :].strip('[]'), 'socket')

    for prefix, kind in (
        ('pipe:', 'pipe'),
        ('/memfd:', 'memfd'),
    ):
        if target.startswith(prefix):
            return kind

    if target.startswith('anon_inode:'):
        return target[len('anon_inode:') :].strip('[]')

    # os.readlink gives surrogates for a name that is not UTF-8.
    return target.encode('utf-8', 'surrogateescape').decode(
        'utf-8', 'backslashreplace'
    )


def _fd_targets(pid):
    """Count the descriptors of a process and read their targets, from one
    listing of /proc/<pid>/fd.  None when there is no such listing."""
    try:
        fds = list(Path(f'/proc/{pid}/fd').iterdir())
    except OSError:
        return None

    targets = []

    for fd in fds:
        try:
            targets.append(os.readlink(fd))
        except OSError:
            # The descriptor closed after the listing.  It still counts,
            # as it does in _count_fds().
            pass

    return len(fds), targets


def _fd_kinds(pid, tables=None, targets=None):
    kinds = Counter()

    if targets is None:
        sample = _fd_targets(pid)
        if sample is None:
            return kinds
        targets = sample[1]

    sockets = (
        _socket_names(pid, tables)
        if any(t.startswith('socket:') for t in targets)
        else {}
    )

    for target in targets:
        kinds[_fd_kind(target, sockets)] += 1

    return kinds


def _fd_leak(name, fds_diff, before, after):
    kinds = _fd_kinds_diff(before, after)
    return f'descriptors leak {name}: {fds_diff:+d} fds, {kinds}'


def _fd_kinds_diff(before, after):
    if not before and not after:
        return 'no /proc fd detail'

    delta = Counter(after)
    delta.subtract(before)
    changed = sorted((k, n) for k, n in delta.items() if n)

    if not changed:
        return 'same descriptor kinds as the baseline'

    return ', '.join(f'{k} {n:+d}' for k, n in changed)


def _count_fds(pid):
    procfile = Path(f'/proc/{pid}/fd')
    if procfile.is_dir():
        return len(list(procfile.iterdir()))

    # With procfs, a process which has no such directory is gone and holds
    # nothing.  The tools below are for the systems without it: the lsof of
    # busybox ignores "-p" and lists every process.
    if Path('/proc/self/fd').is_dir():
        return 0

    try:
        out = subprocess.check_output(
            ['procstat', '-f', pid],
            stderr=subprocess.STDOUT,
        ).decode()
        return len(out.splitlines())

    except (FileNotFoundError, TypeError, subprocess.CalledProcessError):
        pass

    try:
        out = subprocess.check_output(
            ['lsof', '-n', '-p', pid],
            stderr=subprocess.STDOUT,
        ).decode()
        return len(out.splitlines())

    except (FileNotFoundError, TypeError, subprocess.CalledProcessError):
        pass

    return 0


def run_process(target, *args):
    global _processes

    process = Process(target=target, args=args)
    process.start()

    _processes.append(process)


def stop_processes():
    if not _processes:
        return

    fail = False
    for process in _processes:
        if process.is_alive():
            process.terminate()
            process.join(timeout=15)

            if process.is_alive():
                fail = True

    if fail:
        return 'Fail to stop process(es)'


def unit_ps(*args):
    """The lines of "ps" for the processes of this unitd only.

    Another run of the tests on this host can have processes with the same
    titles.  All processes of a unitd are in its process group.  The first
    column of the output must be the PID.
    """

    lines = []

    for line in subprocess.check_output(['ps', *args]).decode().splitlines():
        pid = line.split(None, 1)[0]

        try:
            if os.getpgid(int(pid)) != unit_instance['pgid']:
                continue
        except (ValueError, ProcessLookupError):
            continue

        lines.append(line)

    return '\n'.join(lines)


def pid_by_name(name):
    output = subprocess.check_output(['ps', 'ax', '-O', 'ppid']).decode()
    pids = find_proc(name, output)
    return pids[0] if pids else None


def find_proc(name, ps_output):
    # The line starts with the PID and the PPID.  Match both as whole numbers:
    # a short PPID, as in a new container, is also a part of other PIDs.
    return re.findall(
        fr'^\s*(\d+)\s+{unit_instance["pid"]}\s.*{name}',
        ps_output,
        re.MULTILINE,
    )


def pytest_sessionfinish():
    # --save-log keeps every temp directory, also under --restart.
    if option.save_log:
        Log.print_path(Log.temp_dirs)

    option.restart = True

    unit_stop()

    public_dir(option.cache_dir)
    shutil.rmtree(option.cache_dir)

    # A recovery on the last test leaves option.temp_dir at the dir it
    # kept.  Keep it here too, with its unitd.pgid file and its mounts.
    if option.temp_dir in _retained_temp_dirs:
        return

    if not option.save_log and Path(option.temp_dir).is_dir():
        public_dir(option.temp_dir)
        shutil.rmtree(option.temp_dir)


@pytest.fixture
def date_to_sec_epoch():
    # Seconds since the epoch, independent of the host time zone.  A date
    # with a numeric offset (%z) is converted by that offset.  A date
    # without one is UTC: HTTP dates ("GMT") and OpenSSL validity dates
    # are.  time.mktime() would read it as local time instead, which is
    # off by the zone offset, and by another hour at a DST change.
    def _date_to_sec_epoch(date, template='%a, %d %b %Y %X %Z'):
        parsed = datetime.datetime.strptime(date, template)

        if parsed.tzinfo is None:
            parsed = parsed.replace(tzinfo=datetime.timezone.utc)

        return parsed.timestamp()

    return _date_to_sec_epoch


@pytest.fixture
def findall():
    def _findall(*args, **kwargs):
        return Log.findall(*args, **kwargs)

    return _findall


@pytest.fixture
def is_su():
    return option.is_privileged


@pytest.fixture
def requires_restart():
    # unit_stop() does nothing without --restart, so a test that calls it in
    # its body cannot check anything after the call.  Skip such a test at
    # setup.
    if not option.restart:
        pytest.skip('no restart mode')


@pytest.fixture
def require():
    return check_prerequisites


@pytest.fixture
def search_in_file():
    def _search_in_file(pattern, name='unit.log', flags=re.M):
        return re.search(pattern, Log.read(name), flags)

    return _search_in_file


@pytest.fixture
def sec_epoch():
    # Return a function, not a value.  The fixture runs before the test
    # starts the application, which can take several seconds on a slow
    # host.  Read the clock when the test checks the time.  time.time() is
    # the epoch in UTC; compare it with date_to_sec_epoch(), which is too.
    return time.time


@pytest.fixture()
def skip_alert():
    def _skip(*alerts):
        option.skip_alerts.extend(alerts)

    return _skip


@pytest.fixture()
def skip_fds_check():
    def _skip(main=False, router=False, controller=False):
        _fds_info['main']['skip'] = main
        _fds_info['router']['skip'] = router
        _fds_info['controller']['skip'] = controller

    return _skip


@pytest.fixture()
def system():
    return option.system


@pytest.fixture
def temp_dir():
    return unit_instance['temp_dir']


@pytest.fixture
def unit_pid():
    return unit_instance['process'].pid


@pytest.fixture
def wait_for_record():
    def _wait_for_record(*args, **kwargs):
        return Log.wait_for_record(*args, **kwargs)

    return _wait_for_record
