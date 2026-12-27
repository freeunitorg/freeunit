import os
import signal
import time

# Requests can wait for a process that starts.
time.sleep(float(os.environ.get('START_DELAY', '0')))


def application(environ, start_response):
    body = environ['wsgi.input'].read()
    query = environ.get('QUERY_STRING', '')

    if query.startswith('sleep='):
        time.sleep(float(query[len('sleep=') :]))

    elif query == 'end=kill':
        # As a crash or the OOM killer: nothing in the process can react.
        os.kill(os.getpid(), signal.SIGKILL)
        time.sleep(30)

    elif query == 'end=exit':
        os._exit(1)

    out = str(len(body)).encode()

    start_response(
        '200',
        [
            ('Content-Length', str(len(out))),
            ('X-Pid', str(os.getpid())),
            ('X-Query', query),
        ],
    )

    return [out]
