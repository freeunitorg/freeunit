import asyncio
import sys


async def application(scope, receive, send):
    assert scope['type'] == 'websocket'

    assert (await receive())['type'] == 'websocket.connect'
    await send({'type': 'websocket.accept'})

    # With a delay the frames of the client wait in the queue of the
    # process.  Without one a receive() waits for them.
    await asyncio.sleep(float(dict(scope['headers']).get(b'x-delay', 0)))

    events = []

    while not events or events[-1] != 'websocket.disconnect':
        m = await receive()
        events.append(m['type'])

        if m['type'] == 'websocket.receive':
            events.append(repr(m.get('text') or m.get('bytes')))

        if m['type'] == 'websocket.disconnect':
            print(f'events: {events} {m["code"]}', file=sys.stderr, flush=True)
