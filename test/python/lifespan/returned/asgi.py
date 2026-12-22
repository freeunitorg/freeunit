import os


async def application(scope, receive, send):
    if scope['type'] == 'lifespan':
        await receive()
        await send({'type': 'lifespan.startup.complete'})
        return

    assert scope['type'] == 'http'

    await send(
        {
            'type': 'http.response.start',
            'status': 204,
            'headers': [
                (b'content-length', b'0'),
                (b'x-pid', str(os.getpid()).encode()),
            ],
        }
    )
