# Copyright (C) FreeUnit contributors.

import asyncio
import sys


async def application(scope, receive, send):
    assert (await receive())['type'] == 'websocket.connect'
    await send({'type': 'websocket.accept'})

    # Waits when the client drops the connection.
    first = await receive()

    try:
        second = (await asyncio.wait_for(receive(), 1))['type']
    except asyncio.TimeoutError:
        second = 'timeout'

    try:
        await send({'type': 'websocket.send', 'text': 'late'})
        await send({'type': 'websocket.close'})
        sent = 'sent'
    except RuntimeError as e:
        sent = str(e)

    print(
        f'disconnect: {first["type"]} {second} {sent}',
        file=sys.stderr,
        flush=True,
    )
