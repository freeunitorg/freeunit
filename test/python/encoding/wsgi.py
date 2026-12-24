import sys


def application(environ, start_response):
    start_response(
        '200',
        [
            ('Content-Length', '0'),
            ('X-Encoding', sys.getfilesystemencoding()),
            ('X-Version', f'{sys.version_info[0]}.{sys.version_info[1]}'),
        ],
    )
    return []
