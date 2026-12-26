import os
import threading
import time


def _forever():
    while True:
        time.sleep(1)


# While the file exists, a new process does not start: it exits after some
# time.
if os.path.exists(os.environ['HANG_FILE']):
    time.sleep(4)
    os._exit(0)


def application(environ, start_response):
    # See idle_stuck.
    if environ.get('QUERY_STRING') == 'stuck':
        threading.Thread(target=_forever, daemon=False).start()

    start_response(
        '200', [('Content-Length', '0'), ('X-Pid', str(os.getpid()))]
    )
    return []
