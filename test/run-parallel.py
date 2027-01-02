#!/usr/bin/env python3
"""Runs the test suite in several pytest processes at once.

Each process gets its own files and its own base port (see "Base port" in
test/README.md), so all of them can share one host or one container:

    test/run-parallel.py                        # one process per CPU
    test/run-parallel.py -j 4 -- -m "not slow"  # 4 processes, no slow tests
    test/run-parallel.py --files test/test_tls.py test/test_usr1.py

Arguments after "--" go to every pytest process.  The output of each process
goes to a file; the log of a process that fails is printed at the end.  Do not
start more processes than there are CPUs: some tests measure time.
Name test files with --files, not after "--": every process would run them.
"""

import argparse
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TESTS = Path(__file__).resolve().parent

# The bases that test/unit/port.py accepts.
PORTS = range(8080, 32081, 1000)

# These files stay in one process.  The tests of abstract sockets all use the
# name "@sock", which a base port does not change.
FIRST = re.compile(r'unix_abstract')

# About what a slow test costs, in units of an ordinary test.
SLOW = 40


def cpus():
    if hasattr(os, 'sched_getaffinity'):
        return len(os.sched_getaffinity(0))

    return os.cpu_count() or 1


def weight(path):
    """An estimate from the source, so that there is no table to maintain."""

    text = path.read_text(encoding='utf-8')
    slow = text.count('pytest.mark.slow')

    return len(re.findall(r'^def test_', text, re.MULTILINE)) + slow * SLOW


def split(paths, jobs):
    """Gives each file, the heaviest first, to the process with the least."""

    shards = [[] for _ in range(jobs)]
    load = [0] * jobs

    first = [p for p in paths if FIRST.search(p.name)]
    rest = [p for p in paths if p not in first]

    for path in first:
        shards[0].append(path)
        load[0] += weight(path)

    for path in sorted(rest, key=lambda p: (-weight(p), p.name)):
        n = load.index(min(load))
        shards[n].append(path)
        load[n] += weight(path)

    return [sorted(shard) for shard in shards if shard]


def main():
    parser = argparse.ArgumentParser(
        description='Run the test suite in several pytest processes.'
    )
    parser.add_argument(
        '-j',
        '--jobs',
        type=int,
        help='number of processes (default: the number of CPUs)',
    )
    parser.add_argument(
        '--files',
        nargs='+',
        type=Path,
        help='test files in test/ to split (default: all of them)',
    )
    parser.add_argument(
        '--first-port',
        type=int,
        default=PORTS[0],
        help='base port of the first process (default: %(default)s)',
    )
    parser.add_argument(
        '--junit-prefix',
        help='write a JUnit report to PREFIX-<port>.xml from each process',
    )
    parser.add_argument(
        '--log-dir',
        type=Path,
        help='directory for the output of each process (default: a new one)',
    )
    parser.add_argument(
        'args', nargs='*', help='arguments for pytest, after "--"'
    )
    args = parser.parse_args()

    if args.first_port not in PORTS:
        parser.error('--first-port must be 8080 plus a multiple of 1000')

    ports = PORTS[PORTS.index(args.first_port) :]

    if args.jobs is None:
        args.jobs = min(cpus(), len(ports))

    if not 1 <= args.jobs <= len(ports):
        parser.error(f'--jobs must be from 1 to {len(ports)}')

    if any(arg.startswith('--port') for arg in args.args):
        parser.error('each process has its own --port')

    if any(arg.startswith(('--junitxml', '--junit-xml')) for arg in args.args):
        parser.error('all processes would write to one --junitxml file')

    files = sorted(TESTS.glob('test_*.py'))

    if args.files:
        files = sorted({path.resolve() for path in args.files})
        unknown = [
            path
            for path in files
            if path.parent != TESTS or not path.is_file()
        ]

        if unknown:
            parser.error(f'not a test file in {TESTS}: {unknown[0]}')

    shards = split(files, args.jobs)

    # A shell starts a background job with SIGINT ignored, and the pytest
    # processes would inherit that.
    signal.signal(signal.SIGINT, signal.default_int_handler)

    logs = args.log_dir or Path(tempfile.mkdtemp(prefix='unit-tests-'))
    logs.mkdir(parents=True, exist_ok=True)
    start = time.monotonic()
    running = []

    for port, shard in zip(ports, shards):
        log = logs / f'{port}.log'
        junit = []
        report = None

        if args.junit_prefix:
            report = Path(f'{args.junit_prefix}-{port}.xml')
            report.unlink(missing_ok=True)
            junit = [f'--junitxml={report.resolve()}']

        with open(log, 'wb') as out:
            process = subprocess.Popen(
                [
                    *(sys.executable, '-m', 'pytest', '--port', str(port)),
                    # One cache each, or a run loses the failures of another.
                    *('-o', f'cache_dir=.pytest_cache/{port}'),
                    *junit,
                    *args.args,
                    *(f'test/{path.name}' for path in shard),
                ],
                cwd=TESTS.parent,
                stdout=out,
                stderr=subprocess.STDOUT,
            )

        running.append((process, log, report))

    codes = []
    failed = []

    # Ctrl-C reaches every process of the terminal.  SIGTERM reaches only
    # this one, so pass it on: pytest stops its unitd on SIGINT.
    def stop(signum, frame):
        signal.signal(signal.SIGTERM, signal.SIG_IGN)

        for process, _, _ in running:
            process.send_signal(signal.SIGINT)

        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, stop)

    try:
        for process, log, report in running:
            codes.append(process.wait())

            if report is None:
                # 5: the arguments select no test in the files of this
                # process.
                ok = codes[-1] in (0, 5)
            else:
                # A caller that wants reports, such as CI, names the tests
                # by file: each process must run some and say which.
                ok = codes[-1] == 0 and report.is_file()

            if not ok:
                failed.append(log)

    except KeyboardInterrupt:
        for process, _, _ in running:
            process.wait()

        return 130

    for log in failed:
        print(f'===== {log}')
        print(log.read_text(encoding='utf-8', errors='replace'))

    for _, log, _ in running:
        lines = log.read_text(encoding='utf-8', errors='replace').splitlines()
        print(f'{log}: {lines[-1] if lines else "no output"}')

    print(f'{len(running)} processes, {time.monotonic() - start:.0f} s')

    if failed:
        return 1

    # As pytest does when no test is selected at all.
    return 5 if set(codes) == {5} else 0


if __name__ == '__main__':
    sys.exit(main())
