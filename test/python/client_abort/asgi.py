import asyncio
import sys


async def application(scope, receive, send):
    assert scope['type'] == 'http'

    path = scope['path']

    async def write(body, more=True):
        await send(
            {'type': 'http.response.body', 'body': body, 'more_body': more}
        )

    async def part():
        message = await receive()
        size = len(message.get('body', b''))
        line = f"{path} receive {message['type']} {size}"
        print(line, file=sys.stderr, flush=True)

    await send({'type': 'http.response.start', 'status': 200, 'headers': []})
    await write(b'data: hello\n\n')

    if path == '/quiet':
        await part()
        await part()

    elif path == '/noisy':
        gone = asyncio.ensure_future(asyncio.gather(part(), part()))

        while not gone.done():
            await write(b'data: tick\n\n')
            await asyncio.sleep(0.05)

    elif path == '/slow':
        # A client that still reads must get all of this.
        waiter = asyncio.ensure_future(asyncio.gather(part(), part()))

        await asyncio.sleep(1)
        assert not waiter.done()

        await write(b'data: more\n\n')
        await asyncio.sleep(0.2)
        assert not waiter.done()

    elif path == '/body':
        await asyncio.sleep(1)
        await part()
        await part()

    await write(b'data: end\n\n', more=False)
