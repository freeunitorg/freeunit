# Copyright (C) FreeUnit contributors.

import asyncio
import sys


async def application(scope, receive, send):
    assert (await receive())['type'] == 'websocket.connect'
    await send({'type': 'websocket.accept'})

    # A receive() that is left to wait, not cancelled.
    older = asyncio.ensure_future(receive())
    await asyncio.wait({older}, timeout=0.1)

    text = (await receive())['text']
    await send({'type': 'websocket.send', 'text': text})

    last = (await receive())['type']
    older = (await asyncio.wait_for(older, 1))['type']

    print(f'overlap: {last} {older}', file=sys.stderr, flush=True)
