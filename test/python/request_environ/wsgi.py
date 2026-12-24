import json


def application(environ, start_response):
    names = ('REQUEST_METHOD', 'REQUEST_URI', 'PATH_INFO', 'QUERY_STRING')
    env = {
        k: v
        for k, v in environ.items()
        if k in names or k.startswith('HTTP_')
    }
    body = json.dumps(env).encode()

    start_response(
        '200',
        [
            ('Content-Type', 'application/json'),
            ('Content-Length', str(len(body))),
        ],
    )
    return [body]
