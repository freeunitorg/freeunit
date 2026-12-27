import threading
import time


def nested_list(depth):
    # The parser and the compiler recurse on the C stack once per level.
    return eval('[' * depth + ']' * depth)


def application(environ, start_response):
    delay = float(environ.get('HTTP_X_DELAY', 0))
    depth = int(environ.get('HTTP_X_DEPTH', 0))

    if depth:
        nested_list(depth)

    time.sleep(delay)

    start_response(
        '200',
        [
            ('Content-Length', '0'),
            ('Wsgi-Multithread', str(environ['wsgi.multithread'])),
            ('X-Thread', str(threading.currentThread().ident)),
        ],
    )

    return []
