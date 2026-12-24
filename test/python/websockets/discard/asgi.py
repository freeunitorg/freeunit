async def application(scope, receive, send):
    assert scope['type'] == 'websocket'

    assert (await receive())['type'] == 'websocket.connect'
    await send({'type': 'websocket.accept'})

    while (await receive())['type'] != 'websocket.disconnect':
        pass
