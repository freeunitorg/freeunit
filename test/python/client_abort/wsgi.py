import sys
import time


def log(line):
    print(line, file=sys.stderr, flush=True)


def stream(path):
    end = 'unknown'

    try:
        yield b'data: hello\n\n'

        if path == '/late':
            # The client leaves while the generator is busy.
            time.sleep(1)
            yield b'data: more\n\n'

        elif path == '/pause':
            time.sleep(2.5)

        for _ in range(20):
            time.sleep(0.05)
            yield b'data: tick\n\n'

        # Work after the last part, for example a commit.
        end = 'complete'

    except GeneratorExit:
        end = 'closed'
        raise

    finally:
        log(f'{path} {end}')


class Iterable:
    """Not a generator, and the server must call its close()."""

    def __init__(self, path):
        self.path = path
        self.parts = stream(path)
        self.closed = 0

    def __iter__(self):
        return self

    def __next__(self):
        return next(self.parts)

    def close(self):
        self.closed += 1
        self.parts.close()
        log(f'{self.path} close() call {self.closed}')


def application(environ, start_response):
    path = environ['PATH_INFO']

    write = start_response('200 OK', [('Content-Type', 'text/plain')])

    if path == '/iterable':
        return Iterable(path)

    if path == '/write':
        # write() does not raise when the client is gone.
        for part in stream(path):
            write(part)

        return []

    if path == '/':
        return [b'body']

    return stream(path)
