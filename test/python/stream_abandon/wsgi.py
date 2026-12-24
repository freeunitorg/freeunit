import os
import time


def application(environ, start_response):
    # Stream one chunk every 0.2 s until the file named by X-Stop exists,
    # for X-Duration seconds at most.  Then create the file named by
    # X-Marker: the worker ran the request to its end.
    duration = float(environ.get('HTTP_X_DURATION', 0))
    marker = environ.get('HTTP_X_MARKER')
    stop = environ.get('HTTP_X_STOP')

    write = start_response('200', [('Content-Type', 'text/plain')])

    end = time.monotonic() + duration
    while time.monotonic() < end:
        if stop and os.path.exists(stop):
            break

        write(b'x' * 1024)
        time.sleep(0.2)

    if marker:
        open(marker, 'w', encoding='utf-8').close()

    return []
