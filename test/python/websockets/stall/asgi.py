# Copyright (C) FreeUnit contributors.

import os
import time
from pathlib import Path


async def application(scope, receive, send):
    if scope['type'] == 'websocket':
        while True:
            m = await receive()
            if m['type'] == 'websocket.connect':
                await send({'type': 'websocket.accept'})

            if m['type'] == 'websocket.receive':
                if m.get('text') in ('stall', 'close-stall', 'hold'):
                    if m['text'] == 'close-stall':
                        # A CLOSE frame to the client first; the request
                        # stays open while the stall holds the coroutine.
                        await send({'type': 'websocket.close'})

                    # Block the event loop, so libunit reads nothing from
                    # the port queue while the router fills it.
                    gate = os.environ['UNIT_TEST_STALL_GATE']
                    Path(gate + '.started').touch()
                    # Only a fallback: the test releases the gate.
                    # A slow host needs minutes to send its frames.
                    deadline = time.monotonic() + 600
                    while not Path(gate + '.release').exists():
                        if time.monotonic() >= deadline:
                            raise RuntimeError('stall gate not released')
                        time.sleep(0.01)
                    Path(gate + '.released').touch()
                    if m['text'] != 'hold':
                        # The timeout test has already closed the socket;
                        # do not echo the queued flood during teardown.
                        return
                    continue

                await send(
                    {
                        'type': 'websocket.send',
                        'bytes': m.get('bytes', None),
                        'text': m.get('text', None),
                    }
                )

            if m['type'] == 'websocket.disconnect':
                break
