import json


async def application(scope, receive, send):
    if scope['type'] == 'websocket':
        while True:
            m = await receive()
            if m['type'] == 'websocket.connect':
                await send({'type': 'websocket.accept'})

            if m['type'] == 'websocket.receive':
                await send(
                    {'type': 'websocket.send', 'text': json.loads(m['text'])}
                )

            if m['type'] == 'websocket.disconnect':
                break
