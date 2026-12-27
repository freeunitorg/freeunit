# Copyright (C) FreeUnit contributors.

import asyncio
import sys


async def application(scope, receive, send):
    assert (await receive())['type'] == 'websocket.connect'
    await send({'type': 'websocket.accept'})

    try:
        while True:
            await asyncio.sleep(0.1)
            await send({'type': 'websocket.send', 'text': 'ping'})

    except RuntimeError as e:
        print(f'send: {e}', file=sys.stderr, flush=True)
