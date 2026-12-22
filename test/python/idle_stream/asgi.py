import asyncio
import os


async def application(scope, receive, send):
    if scope['type'] == 'websocket':
        while (await receive())['type'] != 'websocket.disconnect':
            await send({'type': 'websocket.accept'})

        return

    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [(b'x-pid', str(os.getpid()).encode())],
        }
    )

    # Ignores http.disconnect.
    while scope['path'] == '/stream':
        await send(
            {'type': 'http.response.body', 'body': b'x', 'more_body': True}
        )
        await asyncio.sleep(0.1)

    await send({'type': 'http.response.body'})
