# More than UINT32_MAX by 5.  The zero pages take no memory until they are read,
# but a --debug build of unitd makes malloc() fill them.
BODY = bytes(2**32 + 5)


def application(environ, start_response):
    start_response('200', [('Content-Length', str(len(BODY)))])
    return [BODY]
