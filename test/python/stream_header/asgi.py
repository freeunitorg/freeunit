import asyncio


async def application(scope, receive, send):
    assert scope['type'] == 'http'

    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [(b'x-id', scope['path'].strip('/').encode())],
        }
    )

    for _ in range(3):
        await send(
            {
                'type': 'http.response.body',
                'body': b'0123456789' * 50,
                'more_body': True,
            }
        )
        await asyncio.sleep(0.5)

    await send({'type': 'http.response.body', 'body': b''})
