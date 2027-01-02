def application(environ, start_response):
    # The header is too big for a plain message, so it takes a chunk of
    # shared memory, and the body goes into the rest of this chunk.
    start_response(
        '200', [('Content-Length', '100'), ('X-Pad', 'x' * 2000)]
    )

    return [b'x' * 100]
