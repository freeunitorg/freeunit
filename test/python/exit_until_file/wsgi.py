import os
import threading
import time


def _exit():
    time.sleep(0.5)
    os._exit(1)


# A process started while the file does not exist exits soon after
# PROCESS_READY.  An exit at import would come before READY: that is a failed
# start, which the restart back-off does not count.
if not os.path.exists(os.environ['UNIT_EXIT_UNTIL_FILE']):
    threading.Thread(target=_exit, daemon=True).start()


def application(environ, start_response):
    start_response('200', [('Content-Length', '0')])
    return []
