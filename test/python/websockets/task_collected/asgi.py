# Copyright (C) FreeUnit contributors.

import asyncio
import gc
import sys
import weakref

futures = weakref.WeakSet()


async def respond(send):
    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [(b'content-length', b'0')],
        }
    )
    await send({'type': 'http.response.body'})


async def wait(name):
    # Only this frame holds the future.
    future = asyncio.get_running_loop().create_future()
    futures.add(future)

    print(f'{name} task waits', file=sys.stderr, flush=True)

    await future

    print(f'{name} task woke up', file=sys.stderr, flush=True)


async def lifespan(scope, receive, send):
    if scope['type'] != 'lifespan':
        await application(scope, receive, send)
        return

    await receive()
    await send({'type': 'lifespan.startup.complete'})

    await wait('lifespan')

    await receive()
    await send({'type': 'lifespan.shutdown.complete'})


async def application(scope, receive, send):
    if scope['path'] == '/collect':
        gc.collect()
        await respond(send)
        return

    if scope['path'] == '/wake':
        for future in list(futures):
            future.set_result(None)

        await respond(send)
        return

    if scope['type'] == 'websocket':
        await receive()
        await send({'type': 'websocket.accept'})

    await wait(scope['type'])

    if scope['type'] == 'http':
        await respond(send)
