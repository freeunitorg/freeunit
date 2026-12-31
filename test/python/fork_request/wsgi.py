import os
import signal
import time


def _child(environ, base):
    if environ.get('HTTP_X_CLOSE'):
        os.closerange(3, 1024)

    with open(f'{base}.tmp', 'w', encoding='utf-8') as f:
        f.write(str(os.getpid()))

    os.rename(f'{base}.tmp', f'{base}.child')

    for _ in range(200):
        if os.path.exists(f'{base}.go'):
            break
        time.sleep(0.05)

    if environ.get('HTTP_X_DROP'):
        return

    body = environ['wsgi.input'].read()

    with open(f'{base}.tmp', 'wb') as f:
        f.write(body)

    os.rename(f'{base}.tmp', f'{base}.done')


def application(environ, start_response):
    base = environ.get('HTTP_X_FORK')

    if base:
        if os.fork() == 0:
            try:
                _child(environ, base)
            finally:
                os._exit(0)

        os.kill(os.getpid(), signal.SIGKILL)

    body = environ['wsgi.input'].read()

    start_response('200', [('Content-Length', str(len(body)))])
    return [body]
