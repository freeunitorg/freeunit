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
    def read_new():
        # The lines which the teardown has not read yet, the older ones first.
        log = ''
        for name in [*Log.earlier, UNIT_LOG]:
            with open(Log.get_path(name), 'rb') as file:
                start = file.seek(Log.pos.get(name, 0))
                new = file.read()

            log += new.decode('utf-8', 'ignore')

            # unitd may be in the middle of a line.  Read that one again the
            # next time, or an alert split in two halves is seen in neither.
            Log.pos[name] = start + new.rfind(b'\n') + 1

        return log

    @staticmethod
    def set_pos(pos, name=UNIT_LOG):
        Log.pos[name] = pos

    @staticmethod
    def wait_for_record(pattern, name=UNIT_LOG, wait=150, flags=re.M):
        with Log.open(name) as file:
            for _ in range(wait):
                found = re.search(pattern, file.read(), flags)

                if found is not None:
                    break

                time.sleep(0.1)

        return found
