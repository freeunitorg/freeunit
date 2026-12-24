def headers():
    yield (b'content-length', b'4')
    yield (b'x-iterator', b'value')


async def application(scope, receive, send):
    assert scope['type'] == 'http'

    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': headers(),
        }
    )

    await send({'type': 'http.response.body', 'body': b'body'})
