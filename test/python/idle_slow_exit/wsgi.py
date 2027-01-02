import atexit
import time

# The process takes long to exit after the QUIT of the idle timer.
atexit.register(time.sleep, 3)


def application(environ, start_response):
    start_response('200', [('Content-Length', '0')])
    return []
