import os
import sys


def application(environ, start_response):
    print(environ['QUERY_STRING'], 'x' * 1000, file=sys.stderr, flush=True)

    body = str(os.getpid()).encode()
    start_response('200 OK', [('Content-Length', str(len(body)))])
    return [body]
