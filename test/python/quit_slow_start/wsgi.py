import os
import threading
import time


def _forever():
    while True:
        time.sleep(1)


# The process is still starting for this time, and then it never exits by
# itself: the interpreter waits for the thread.
time.sleep(2)
threading.Thread(target=_forever, daemon=False).start()


def application(environ, start_response):
    start_response(
        '200', [('Content-Length', '0'), ('X-Pid', str(os.getpid()))]
    )
    return []
