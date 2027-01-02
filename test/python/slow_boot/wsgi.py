import time

time.sleep(2)


def application(environ, start_response):
    time.sleep(0.1)
    start_response('200', [('Content-Length', '0')])
    return []
