"""Messages with a string that has no UTF-8 form: a lone surrogate."""

lifespan_error = None


async def error_of(send, message):
    """Returns the name of the exception that send() raises."""
    try:
        await send(message)

    except Exception as e:
        return type(e).__name__

    return 'no exception'


async def application(scope, receive, send):
    global lifespan_error

    if scope['type'] == 'lifespan':
        await receive()
        lifespan_error = await error_of(
            send, {'type': 'lifespan.startup.complete\udc80'}
        )
        await send({'type': 'lifespan.startup.complete'})

        await receive()
        await send({'type': 'lifespan.shutdown.complete'})

    elif scope['type'] == 'websocket':
        await receive()
        await send({'type': 'websocket.accept'})

        # The client reads the handshake response before the next frame.
        await receive()

        error = await error_of(
            send, {'type': 'websocket.send\udc80', 'text': ''}
        )
        await send({'type': 'websocket.send', 'text': error})

    else:
        error = await error_of(
            send, {'type': 'http.response.start\udc80', 'status': 200}
        )
        body = f'{lifespan_error} {error}'.encode()

        await send(
            {
                'type': 'http.response.start',
                'status': 200,
                'headers': [(b'content-length', str(len(body)).encode())],
            }
        )
        await send({'type': 'http.response.body', 'body': body})


async def startup_failed(scope, receive, send):
    if scope['type'] == 'lifespan':
        await receive()
        await send(
            {'type': 'lifespan.startup.failed', 'message': 'blah \udc80'}
        )
