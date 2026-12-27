def application(env, start_response):
    if env['PATH_INFO'] == '/status':
        start_response(env['QUERY_STRING'], [('Content-Length', '1')])
        return [b'X']

    start_response('200', [('Content-Length', '3')])

    # The status is not a number, so this call fails and the headers of the
    # first one stay.
    try:
        start_response('bad', [])
    except TypeError:
        pass

    return [b'abc', b'def']
