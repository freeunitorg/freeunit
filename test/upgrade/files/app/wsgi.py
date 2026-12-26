import os


def describe(environ, name):
    body = environ['wsgi.input'].read()

    lines = [
        f'app={name}',
        f'method={environ["REQUEST_METHOD"]}',
        f'script_name={environ.get("SCRIPT_NAME", "")}',
        f'path_info={environ["PATH_INFO"]}',
        f'request_uri={environ.get("REQUEST_URI", "")}',
        f'query_string={environ.get("QUERY_STRING", "")}',
        f'scheme={environ["wsgi.url_scheme"]}',
        f'protocol={environ["SERVER_PROTOCOL"]}',
        f'remote_addr={environ.get("REMOTE_ADDR", "")}',
        f'content_type={environ.get("CONTENT_TYPE", "")}',
        f'content_length={environ.get("CONTENT_LENGTH", "")}',
        f'x_probe={environ.get("HTTP_X_PROBE", "")}',
        f'body_length={len(body)}',
        f'environment={os.environ.get("UPGRADE_FIXTURE", "")}',
        f'cwd={os.path.basename(os.getcwd())}',
    ]

    return '\n'.join(lines).encode()


def respond(environ, start_response, name):
    body = describe(environ, name)

    start_response(
        '200 OK',
        [
            ('Content-Type', 'text/plain'),
            ('Content-Length', str(len(body))),
            ('X-App', name),
        ],
    )

    return [body]


def application(environ, start_response):
    return respond(environ, start_response, 'wsgi')


def target_a(environ, start_response):
    return respond(environ, start_response, 'target_a')


def target_b(environ, start_response):
    return respond(environ, start_response, 'target_b')
