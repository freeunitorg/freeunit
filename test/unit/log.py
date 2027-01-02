import glob
import os
import re
import sys
import time

from unit.option import option

UNIT_LOG = 'unit.log'


def print_log_on_assert(func):
    def inner_function(*args, **kwargs):
        try:
            func(*args, **kwargs)
        except AssertionError as exception:
            Log.print_log(*args, **kwargs)
            exception.log_printed = True
            raise exception

    return inner_function


class Log:
    pos = {}
    # Files which unitd wrote to before a test made it open a new unit.log.
    earlier = []
    # The temp directories of this session, for the output of --save-log.
    temp_dirs = []

    @staticmethod
    @print_log_on_assert
    def check_alerts(log=None):
        if log is None:
            log = Log.read()

        found = False
        alerts = re.findall(r'.+\[alert\].+', log)

        if alerts:
            found = True

            if option.detailed:
                print('\nAll alerts/sanitizer errors found in log:')
                _ = [print(alert) for alert in alerts]

        if option.skip_alerts:
            for skip in option.skip_alerts:
                alerts = [al for al in alerts if re.search(skip, al) is None]

        assert not alerts, 'alert(s)'

        sanitizer_errors = re.findall('.+Sanitizer.+', log)

        assert not sanitizer_errors, 'sanitizer error(s)'

        if found and option.detailed:
            print('skipped.')

    @staticmethod
    def findall(pattern, name=UNIT_LOG, flags=re.M):
        return re.findall(pattern, Log.read(name), flags)

    @staticmethod
    def get_path(name=UNIT_LOG):
        return f'{option.temp_dir}/{name}'

    @staticmethod
    def open(name=UNIT_LOG, encoding='utf-8'):
        file = open(Log.get_path(name), 'r', encoding=encoding, errors='ignore')
        file.seek(Log.pos.get(name, 0))

        return file

    @staticmethod
    def print_log(log=None):
        Log.print_path()

        if option.print_log:
            os.set_blocking(sys.stdout.fileno(), True)
            sys.stdout.flush()

            if log is None:
                log = Log.read()

            sys.stdout.write(log)

    @staticmethod
    def print_path(temp_dirs=None):
        # unit.log.* hold the earlier parts, if a test reopened the log.
        # stderr.log is what a "Unitd" printed before it opened its log.
        # An empty list is a session which made no directory at all.
        if temp_dirs is None:
            temp_dirs = [option.temp_dir]

        paths = []
        for temp_dir in temp_dirs:
            # Only the files which are there: a directory may be gone.
            directory = glob.escape(temp_dir)
            # A test may move the log into a directory of its own.
            for name in (f'{UNIT_LOG}*', 'stderr.log', f'*/{UNIT_LOG}*'):
                found = sorted(glob.glob(f'{directory}/{name}'))
                paths += filter(os.path.isfile, found)

        print(f'Path to {UNIT_LOG}:\n' + '\n'.join(paths) + '\n')

    @staticmethod
    def read(*args, **kwargs):
        with Log.open(*args, **kwargs) as file:
            return file.read()

    @staticmethod
    def read_new(last=False):
        # The lines which the teardown has not read yet, the older ones first.
        # unitd may be in the middle of a line.  Leave that one for the next
        # time, unless this read is the last one of the test.
        log = ''
        for name in list(Log.earlier):
            try:
                lines = Log._read_lines(name, last)
            except FileNotFoundError:
                # The checks of the teardown must go on without this file.
                print(f'\n{name} is gone, not read', file=sys.stderr)
                Log.earlier.remove(name)
                Log.pos.pop(name, None)
                continue

            # The next file does not go on with this line.
            if lines and not lines.endswith('\n'):
                lines += '\n'

            log += lines

        return log + Log._read_lines(UNIT_LOG, last)

    @staticmethod
    def _read_lines(name, last):
        pos = Log.pos.get(name, 0)

        with open(Log.get_path(name), 'rb') as file:
            # Also a part before "pos": see below.
            start = file.seek(max(pos - 4096, 0))
            seen = pos - start
            data = file.read()

            if last:
                # Give a line that is being written the time to end.
                for _ in range(10):
                    if len(data) <= seen or data.endswith(b'\n'):
                        break

                    time.sleep(0.01)
                    data += file.read()

        end = len(data) if last else data.rfind(b'\n') + 1
        if end <= seen:
            return ''

        # The last read of the test before may have returned a line in part.
        # Return it again, now with the rest: an alert that was cut must not
        # be lost, even if it can count for both tests then.
        begin = data.rfind(b'\n', 0, seen) + 1
        Log.pos[name] = start + end

        return data[begin:end].decode('utf-8', 'ignore')

    @staticmethod
    def set_pos(pos, name=UNIT_LOG):
        Log.pos[name] = pos

    @staticmethod
    def wait_for_record(pattern, name=UNIT_LOG, wait=150, flags=re.M):
        def search(data):
            log = data.decode(errors='ignore')
            log = log.replace('\r\n', '\n').replace('\r', '\n')

            return re.search(pattern, log, flags)

        # A read can end in the middle of a record that is being written, or
        # of a character.  So search whole lines only, but all that was read,
        # because a pattern can span lines.
        data = b''

        with Log.open(name) as file:
            for _ in range(wait):
                data += file.buffer.read()
                found = search(data[: data.rfind(b'\n') + 1])

                if found is not None:
                    return found

                time.sleep(0.1)

            data += file.buffer.read()

        # The wait is over: take a record that has no newline.
        return search(data)
