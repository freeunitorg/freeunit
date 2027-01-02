import os
import time


def _forever():
    while True:
        yield b'x'
        time.sleep(0.1)


def application(environ, start_response):
    start_response('200', [('X-Pid', str(os.getpid()))])

    return _forever() if environ['PATH_INFO'] == '/stream' else []
