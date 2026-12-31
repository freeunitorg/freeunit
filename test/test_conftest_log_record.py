import pytest

from unit import log
from unit.log import UNIT_LOG, Log
from unit.option import Options

NAME = 'split.log'


@pytest.fixture
def write_split(monkeypatch, temp_dir):
    """Write a log up to "cut", the rest comes after some pauses."""
    with open(f'{temp_dir}/{NAME}', 'wb', buffering=0) as file:

        def write(record, cut=None, pauses=1):
            sleeps = []

            def sleep(_):
                # wait_for_record() sleeps after a read that was not enough.
                sleeps.append(1)

                if len(sleeps) == pauses and cut is not None:
                    file.write(record[cut:])

            file.write(record[:cut])
            monkeypatch.setattr(log.time, 'sleep', sleep)

            return sleeps

        yield write


# Each of the two last letters has two bytes; 12 is inside the first one.
@pytest.mark.parametrize('cut', [8, 12], ids=['word', 'character'])
def test_conftest_log_record_split(cut, write_split):
    """wait_for_record() finds a record that one read sees only in part."""
    write_split('one\ntwo thr\u00e9\u00e9\n'.encode(), cut)

    assert Log.wait_for_record('^two thr\u00e9\u00e9$', NAME, 5) is not None


# After pause 5 there is only the read at the end of the wait.
@pytest.mark.parametrize('pauses', [1, 3, 5])
def test_conftest_log_record_split_match(pauses, write_split):
    """wait_for_record() does not return a value that the read has cut."""
    write_split(b'one\nsize 123\n', 10, pauses)

    assert Log.wait_for_record(r'^size (\d+)$', NAME, 5)[1] == '123'


def test_conftest_log_record_split_lines(write_split):
    """wait_for_record() finds a pattern over two lines of two reads."""
    write_split(b'one\ntwo', 4)

    assert Log.wait_for_record(r'^one\ntwo$', NAME, 5) is not None


@pytest.mark.parametrize(
    'record, pattern, waits',
    [
        (b'one\ntwo\n', r'^two\n', 0),
        (b'one\r\ntwo\r\n', r'^one\ntwo$', 0),
        (b'one\ntw', r'^one$', 0),
        (b'one\rtwo\n', r'^one\ntwo$', 0),
        (b'one\ntwo', r'^two$', 5),
    ],
    ids=['line', 'crlf', 'before', 'cr', 'no newline'],
)
def test_conftest_log_record_whole(record, pattern, waits, write_split):
    """wait_for_record() waits only for a record that has no newline."""
    sleeps = write_split(record)

    assert Log.wait_for_record(pattern, NAME, 5) is not None
    assert len(sleeps) == waits


@pytest.fixture
def log_dir(monkeypatch, tmp_path):
    """Give Log a directory of its own, not the one of the shared unitd."""
    # Options keeps its values in a class dict; see test_conftest_fd_kinds.py.
    monkeypatch.setitem(Options._options, 'temp_dir', str(tmp_path))
    monkeypatch.setattr(Log, 'pos', {})
    monkeypatch.setattr(Log, 'earlier', [])

    return tmp_path


def test_conftest_log_record_read_new(log_dir):
    """read_new() returns each line once, also one that a read has cut."""
    record = 'one\ntwo thr\u00e9e\nend'.encode()

    # 12 is inside the character of two bytes.
    (log_dir / UNIT_LOG).write_bytes(record[:12])
    assert Log.read_new() == 'one\n'

    (log_dir / UNIT_LOG).write_bytes(record)
    assert Log.read_new() == 'two thr\u00e9e\n'
    assert Log.read_new(last=True) == 'end'
    assert Log.read_new(last=True) == ''


def test_conftest_log_record_read_new_last(log_dir, monkeypatch):
    """The last read_new() gives a line that is being written time to end."""
    path = log_dir / UNIT_LOG
    path.write_text('one\ntw')
    monkeypatch.setattr(
        log.time, 'sleep', lambda _: path.write_text('one\ntwo\n')
    )

    assert Log.read_new(last=True) == 'one\ntwo\n'


@pytest.mark.parametrize('size', [0, 5000])
def test_conftest_log_record_read_new_late(size, log_dir):
    """read_new() returns a line again when its end comes in the next test."""
    path = log_dir / UNIT_LOG
    old = 'x' * size + '\n'

    path.write_text(f'{old}one [ale')
    assert Log.read_new(last=True) == f'{old}one [ale'
    assert Log.read_new() == ''
    assert Log.read_new(last=True) == ''

    path.write_text(f'{old}one [alert] two')
    assert Log.read_new() == ''

    path.write_text(f'{old}one [alert] two\nthree\n')
    assert Log.read_new() == 'one [alert] two\nthree\n'
    assert Log.read_new(last=True) == ''


def test_conftest_log_record_read_new_long(log_dir):
    """read_new() does not return a long line without an end again."""
    path = log_dir / UNIT_LOG
    path.write_text('x' * 5000)

    assert Log.read_new(last=True) == 'x' * 5000
    assert Log.read_new() == ''

    path.write_text('x' * 5001)

    assert Log.read_new() == ''
    assert Log.read_new(last=True) == 'x' * 4097


def test_conftest_log_record_read_new_parts(log_dir):
    """read_new() does not join lines of two files."""
    (log_dir / 'unit.log.1').write_text('one')
    (log_dir / UNIT_LOG).write_text('two\n')
    Log.earlier.append('unit.log.1')

    assert Log.read_new(last=True) == 'one\ntwo\n'
    assert Log.read_new(last=True) == ''


def test_conftest_log_record_read_new_missing(log_dir, capfd):
    """read_new() goes on when an earlier part of the log is gone."""
    for name in ('unit.log.1', 'unit.log.3', UNIT_LOG):
        (log_dir / name).write_text(f'{name}\n')

    Log.earlier += ['unit.log.1', 'unit.log.2', 'unit.log.3']

    assert Log.read_new() == f'unit.log.1\nunit.log.3\n{UNIT_LOG}\n'
    assert 'unit.log.2 is gone' in capfd.readouterr().err
    assert Log.earlier == ['unit.log.1', 'unit.log.3']
