import asyncio
import sys
import weakref


async def send_after_done(send):
    await asyncio.sleep(0.5)

    try:
        await send({'type': 'http.response.body', 'body': b'late'})
    except RuntimeError as e:
        print(f'send after done: {e}', file=sys.stderr, flush=True)


async def receive_after_done(receive):
    await asyncio.sleep(0.5)

    msg = await receive()
    print(f'receive after done: {msg["type"]}', file=sys.stderr, flush=True)


async def respond(send, body):
    await send(
        {
            'type': 'http.response.start',
            'status': 200,
            'headers': [(b'content-length', str(len(body)).encode())],
        }
    )
    await send({'type': 'http.response.body', 'body': body})


async def application(scope, receive, send):
    assert scope['type'] == 'http'

    path = scope['path']

    if path == '/waiters':
        msg = await receive()
        assert msg['type'] == 'http.request'

        waiters = [asyncio.ensure_future(receive()) for _ in range(3)]
        await asyncio.sleep(0.1)

        pending = sum(1 for w in waiters if not w.done())
        await respond(send, str(pending).encode())

        types = [(await w)['type'] for w in waiters]
        print(f'waiters: {",".join(types)}', file=sys.stderr, flush=True)
        return

    if path == '/cancelled':
        await receive()
        first = receive()

        refs = []
        for _ in range(10):
            waiter = receive()
            waiter.cancel()
            refs.append(weakref.ref(waiter))

        del waiter
        receive()

        left = sum(1 for r in refs if r() is not None)
        await respond(send, str(left).encode())
        await first
        return

    if path == '/after_done':
        asyncio.ensure_future(send_after_done(send))
        asyncio.ensure_future(receive_after_done(receive))
        await respond(send, b'first')
        return

    await asyncio.sleep(1)
    await respond(send, b'second')
