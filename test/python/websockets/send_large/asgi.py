async def application(scope, receive, send):
    assert scope['type'] == 'websocket'

    assert (await receive())['type'] == 'websocket.connect'
    await send({'type': 'websocket.accept'})

    m = await receive()

    if m['type'] == 'websocket.receive':
        await send({'type': 'websocket.send', 'bytes': bytes(int(m['text']))})
        await receive()
