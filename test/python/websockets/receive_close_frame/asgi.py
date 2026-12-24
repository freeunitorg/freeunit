# Copyright (C) FreeUnit contributors.

import asyncio
import sys


async def application(scope, receive, send):
    assert (await receive())['type'] == 'websocket.connect'
    await send({'type': 'websocket.accept'})
    mode = (await receive())['text']

    waiting = [asyncio.ensure_future(receive()) for _ in range(2)]

    if mode == 'cancel':
        newest = asyncio.ensure_future(receive())
        await asyncio.wait({newest}, timeout=0.1)
        newest.cancel()

    await asyncio.sleep(0.1)
    await send({'type': 'websocket.send', 'text': 'ready'})

    try:
        msgs = await asyncio.wait_for(asyncio.gather(*waiting), 2)
        msgs.append(await asyncio.wait_for(receive(), 2))
        res = [msg['code'] for msg in msgs]
    except asyncio.TimeoutError:
        res = 'timeout'

    print(f'{mode}: {res}', file=sys.stderr, flush=True)
