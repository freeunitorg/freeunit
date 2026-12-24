async def application(scope, receive, send):
    if scope['type'] == 'lifespan':
        while True:
            message = await receive()

            if message['type'] == 'lifespan.startup':
                await send({'type': 'lifespan.startup.complete'})

            elif message['type'] == 'lifespan.shutdown':
                await send({'type': 'lifespan.shutdown.complete'})
                return

    assert scope['type'] == 'http'

    length = 0

    while True:
        message = await receive()
        length += len(message.get('body', b''))

        if not message.get('more_body'):
            break

    body = '\n'.join(
        [
            'app=asgi',
            f'method={scope["method"]}',
            f'root_path={scope.get("root_path", "")}',
            f'path={scope["path"]}',
            f'query_string={scope["query_string"].decode()}',
            f'scheme={scope["scheme"]}',
            f'http_version={scope["http_version"]}',
            f'body_length={length}',
        ]
    ).encode()

    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [
                (b'content-type', b'text/plain'),
                (b'content-length', str(len(body)).encode()),
                (b'x-app', b'asgi'),
            ],
        }
    )
    await send({'type': 'http.response.body', 'body': body})
