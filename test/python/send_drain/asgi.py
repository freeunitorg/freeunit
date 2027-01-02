# Copyright (C) FreeUnit contributors.

import asyncio
import sys


async def application(scope, receive, send):
    assert scope['type'] == 'http'

    await receive()

    order = []

    async def listen():
        msg = await receive()
        order.append('receive')
        return msg

    listener = asyncio.ensure_future(listen())

    body = b'x' * int(dict(scope['headers'])[b'x-length'])

    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [(b'content-length', str(len(body)).encode())],
        }
    )

    # More than the shared memory holds: this send() waits.
    sent = send({'type': 'http.response.body', 'body': body})
    waited = asyncio.isfuture(sent)
    await sent
    order.append('send')

    try:
        msgs = [await asyncio.wait_for(f, 3) for f in (listener, receive())]
        result = ' '.join(msg['type'] for msg in msgs)
    except asyncio.TimeoutError:
        result = 'timeout'

    print(f'drain: {waited} {order[0]} {result}', file=sys.stderr, flush=True)
