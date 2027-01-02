# Copyright (C) FreeUnit contributors.

import asyncio
import sys


async def readers(receive):
    msgs = await asyncio.gather(receive(), receive())
    types = ' '.join(msg['type'] for msg in msgs)
    print(f'end: {types}', file=sys.stderr, flush=True)


async def application(scope, receive, send):
    assert (await receive())['type'] == 'websocket.connect'
    await send({'type': 'websocket.accept'})
    await receive()

    # Both wait when the application returns.
    asyncio.ensure_future(readers(receive))
    await asyncio.sleep(0.1)
    await send({'type': 'websocket.close'})
