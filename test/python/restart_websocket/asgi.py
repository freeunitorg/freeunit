import asyncio


async def application(scope, receive, send):
    if scope['type'] == 'websocket':
        while True:
            message = await receive()

            if message['type'] == 'websocket.connect':
                # A restart can arrive while the handshake waits.
                if scope['path'] == '/slow':
                    await asyncio.sleep(2)

                await send({'type': 'websocket.accept'})

            elif message['type'] == 'websocket.disconnect':
                return

            else:
                await send(
                    {'type': 'websocket.send', 'text': message.get('text')}
                )

    if scope['type'] != 'http':
        return

    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [(b'content-length', b'0')],
        }
    )
    await send({'type': 'http.response.body'})
