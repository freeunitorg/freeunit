import time


def application(environ, start_response):
    if environ['REQUEST_METHOD'] == 'GET':
        # Long enough that the next request always waits in the queue.
        time.sleep(0.02)

    content_length = int(environ.get('CONTENT_LENGTH') or 0)
    body = environ['wsgi.input'].read(content_length)
    resp = str(len(body)).encode()

    start_response('200', [('Content-Length', str(len(resp)))])
    return [resp]
