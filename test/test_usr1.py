import os
import signal
import time
from pathlib import Path

import pytest
from unit.applications.lang.python import ApplicationPython
from unit.log import Log
from unit.utils import waitforfiles

prerequisites = {'modules': {'python': 'any'}}

client = ApplicationPython()


def move_log(log_old):
    # Call it inside the "try" which has keep_old_log() in its "finally".
    Log.pos[log_old] = Log.pos.get('unit.log', 0)
    os.rename(Log.get_path(), Log.get_path(log_old))
    Log.set_pos(0)


def keep_old_log(log_old):
    # unitd writes to a new unit.log, and the two files are not joined.  The
    # teardown reads the old one too, from the offset saved for it.
    if not Path(Log.get_path(log_old)).is_file():
        return

    try:
        # Not rename(): a late reopen may make unit.log meanwhile.
        os.link(Log.get_path(log_old), Log.get_path())

    except FileExistsError:
        Log.earlier.append(log_old)

    else:
        # The test failed before the reopen: unitd still writes to this file.
        Log.set_pos(Log.pos.pop(log_old))
        os.unlink(Log.get_path(log_old))


def test_usr1_access_log(search_in_file, temp_dir, unit_pid, wait_for_record):
    client.load('empty')

    log = 'access.log'
    log_new = 'new.log'
    log_path = f'{temp_dir}/{log}'

    assert 'success' in client.conf(
        f'"{log_path}"', 'access_log'
    ), 'access log configure'

    assert waitforfiles(log_path), 'open'

    Path(log_path).rename(f'{temp_dir}/{log_new}')

    assert client.get()['status'] == 200

    assert (
        wait_for_record(r'"GET / HTTP/1.1" 200 0 "-" "-"', log_new) is not None
    ), 'rename new'
    assert not Path(log_path).is_file(), 'rename old'

    os.kill(unit_pid, signal.SIGUSR1)

    assert waitforfiles(log_path), 'reopen'

    assert client.get(url='/usr1')['status'] == 200

    assert (
        wait_for_record(r'"GET /usr1 HTTP/1.1" 200 0 "-" "-"', log) is not None
    ), 'reopen 2'
    assert search_in_file(r'/usr1', log_new) is None, 'rename new 2'


@pytest.mark.slow
def test_usr1_access_log_not_current(temp_dir, unit_pid, wait_for_record):
    # A request of the old configuration keeps its log open, and the next
    # configuration with the same path uses that log again.
    client.load('delayed')

    assert 'success' in client.conf(
        [
            {
                "match": {"uri": "/long"},
                "action": {"pass": "applications/delayed"},
            },
            {"action": {"return": 200}},
        ],
        'routes',
    )
    assert 'success' in client.conf('"routes"', 'listeners/*:8080/pass')

    # Start the worker first: the configuration changes while it works.
    assert client.get(url='/long')['status'] == 200

    log_path = f'{temp_dir}/access.log'

    assert 'success' in client.conf(f'"{log_path}"', 'access_log')

    sock = client.get(
        headers={
            'Host': 'localhost',
            'Content-Length': '0',
            'X-Parts': '1',
            'X-Delay': '8',
            'Connection': 'close',
        },
        url='/long',
        no_recv=True,
    )

    assert client.get(url='/first')['status'] == 200
    assert wait_for_record(r'"GET /first', 'access.log') is not None

    assert 'success' in client.conf(f'"{temp_dir}/other.log"', 'access_log')

    Path(log_path).rename(f'{temp_dir}/access.log.1')

    os.kill(unit_pid, signal.SIGUSR1)

    assert waitforfiles(log_path), 'reopen'

    assert 'success' in client.conf(f'"{log_path}"', 'access_log')
    assert client.get(url='/second')['status'] == 200

    assert (
        wait_for_record(r'"GET /second', 'access.log') is not None
    ), 'new file'

    client.recvall(sock)
    sock.close()

    assert wait_for_record(r'"GET /long', 'access.log') is not None, 'long'


def test_usr1_unit_log(search_in_file, temp_dir, unit_pid, wait_for_record):
    client.load('log_body')

    log_new = f'unit.log.usr1.{time.time_ns()}'
    log_path = f'{temp_dir}/unit.log'

    try:
        move_log(log_new)

        body = 'body_for_a_log_new\n'
        assert client.post(body=body)['status'] == 200

        assert wait_for_record(body, log_new) is not None, 'rename new'
        assert not Path(log_path).is_file(), 'rename old'

        os.kill(unit_pid, signal.SIGUSR1)

        assert waitforfiles(log_path), 'reopen'

        # The worker gets the new log by a message: poll for it.
        for _ in range(50):
            assert client.post(body='body_for_a_probe\n')['status'] == 200

            if wait_for_record('body_for_a_probe', wait=1) is not None:
                break
        else:
            assert False, 'the worker did not reopen the log'

        body = 'body_for_a_log_unit\n'
        assert client.post(body=body)['status'] == 200

        assert wait_for_record(body) is not None, 'rename new'
        assert search_in_file(body, log_new) is None, 'rename new 2'

    finally:
        keep_old_log(log_new)


def test_usr1_process_starts(
    search_in_file, temp_dir, unit_pid, wait_for_record
):
    """The log files are opened again while an application process starts.

    Main has no queue of such a process yet.  It wrote CHANGE_FILE to the bare
    socket, and the process then took each later message on the socket one
    too late.  Its first request waited for a shared memory segment that had
    arrived already.
    """

    app_dir = f'{temp_dir}/slow_start'
    os.mkdir(app_dir)

    Path(f'{app_dir}/wsgi.py').write_text(
        """import os
import sys
import time

# The import goes on until the test has sent the signal.
print('slow_start_import', file=sys.stderr, flush=True)

for _ in range(300):
    if os.path.exists('go'):
        break

    time.sleep(0.1)
else:
    raise TimeoutError('no "go" file')


def application(environ, start_response):
    print(environ['HTTP_X_LOG'], file=sys.stderr, flush=True)

    start_response('200', [('Content-Length', '0')])
    return []
""",
        encoding='utf-8',
    )

    assert 'success' in client.conf(
        {
            "listeners": {"*:8080": {"pass": "applications/slow_start"}},
            "applications": {
                "slow_start": {
                    "type": client.get_application_type(),
                    "processes": {"max": 1, "spare": 0, "idle_timeout": 60},
                    "path": app_dir,
                    "working_directory": app_dir,
                    "module": "wsgi",
                }
            },
        }
    )

    def headers(record):
        return {'Host': 'localhost', 'X-Log': record, 'Connection': 'close'}

    log_new = f'unit.log.usr1_starts.{time.time_ns()}'
    log_path = f'{temp_dir}/unit.log'

    sock = client.get(headers=headers('first_request'), no_recv=True)

    try:
        # The process of the request imports the application meanwhile.
        assert wait_for_record('slow_start_import') is not None, 'import'

        move_log(log_new)

        os.kill(unit_pid, signal.SIGUSR1)

        assert waitforfiles(log_path), 'reopen'

        # Main has handled the signal before it can see the process ready.
        Path(f'{app_dir}/go').touch()

        resp = client.recvall(sock, read_timeout=4)

        assert resp.startswith(b'HTTP/1.1 200'), 'first request'

        assert client.get(headers=headers('second_request'))['status'] == 200

        assert wait_for_record('second_request') is not None, 'new log'
        assert search_in_file('second_request', log_new) is None, 'old log'

    finally:
        # Do not leave the import waiting if the test failed.
        Path(f'{app_dir}/go').touch()
        sock.close()
        keep_old_log(log_new)
