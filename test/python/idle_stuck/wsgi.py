import os
import threading
import time

_started = False


def _forever():
    while True:
        time.sleep(1)


def application(environ, start_response):
    global _started

    # A thread that is not a daemon: the interpreter waits for it at exit,
    # so the process does not exit after the QUIT.  Only on request, so
    # that the process started after it exits normally.
    if environ.get('QUERY_STRING') == 'stuck' and not _started:
        _started = True
        threading.Thread(target=_forever, daemon=False).start()

    start_response(
        '200', [('Content-Length', '0'), ('X-Pid', str(os.getpid()))]
    )
    return []
