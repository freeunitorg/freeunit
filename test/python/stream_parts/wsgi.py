import time


def application(environ, start_response):
    parts = int(environ.get('HTTP_X_PARTS', 4))
    delay = float(environ.get('HTTP_X_DELAY', 1))

    # A wait before the status line: nothing reaches the router until then.
    time.sleep(float(environ.get('HTTP_X_WAIT', 0)))

    start_response('200', [('Content-Type', 'text/plain')])

    def body():
        for i in range(parts):
            if i > 0:
                time.sleep(delay)

            yield f'part{i}\n'.encode()

    return body()
