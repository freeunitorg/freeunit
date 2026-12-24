import sys
import threading
import time


def work():
    time.sleep(0.4)
    print('daemon thread finished', file=sys.stderr, flush=True)


def application(environ, start_response):
    # On a thread that Python did not start, this adds a dummy thread object.
    threading.current_thread()

    time.sleep(0.2)

    if environ['PATH_INFO'] == '/daemon':
        threading.Thread(target=work, daemon=True).start()

    start_response('200', [('Content-Length', '0')])
    return []
