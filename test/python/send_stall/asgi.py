import asyncio
import os
import time


async def wait(path):
    # Bounded, so that a failed test does not leave a process that waits.
    deadline = time.monotonic() + 20

    while not os.path.exists(path) and time.monotonic() < deadline:
        await asyncio.sleep(0.01)


async def application(scope, receive, send):
    assert scope['type'] == 'http'

    async def part(data, more=True):
        await send(
            {'type': 'http.response.body', 'body': data, 'more_body': more}
        )

    headers = dict(scope['headers'])
    steps = headers.get(b'x-steps', b'').decode()

    await send(
        {'type': 'http.response.start', 'status': 200, 'headers': []}
    )

    if steps == '':
        await part(b'ok', False)

    elif headers[b'x-role'] == b'fill':
        # More data than "shm" allows.
        await wait(f'{steps}/fill')
        await part(b'f' * (12 * 1024 * 1024), False)

    else:
        # A small part for the port queue, then one that is too large for it.
        await wait(f'{steps}/small')
        await part(b's' * 10)

        with open(f'{steps}/small.sent', 'wb'):
            pass

        await wait(f'{steps}/large')
        await part(b'l' * 700)
        await part(b'', False)
