async def application(scope, receive, send):
    assert scope['type'] == 'websocket'

    while True:
        m = await receive()

        if m['type'] == 'websocket.connect':
            await send(
                {
                    'type': 'websocket.accept',
                    'headers': iter([(b'x-iterator', b'value')]),
                }
            )

        if m['type'] == 'websocket.disconnect':
            break
