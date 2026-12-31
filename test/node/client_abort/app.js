const {PassThrough} = require('stream');

const log = (...args) => console.error(...args);

require('http').createServer((req, res) => {
    const path = req.url;

    if (path === '/') {
        res.end('ok');
        return;
    }

    res.on('close', () => log(path, 'res close', res.destroyed));
    res.on('finish', () => log(path, 'res finish'));
    res.on('error', (err) => log(path, 'res error', err.message));
    req.on('close', () => log(path, 'req close'));

    if (path === '/pipe') {
        /* A source that ends only if something reads it. */
        const src = new PassThrough({highWaterMark: 16});
        let n = 0;

        const feed = setInterval(() => {
            if (src.write('data: tick\n\n') && ++n === 40) {
                clearInterval(feed);
                src.end();
            }
        }, 20);

        src.on('close', () => log(path, 'src close'));

        res.write('data: hello\n\n');
        src.pipe(res);
        return;
    }

    res.write('data: hello\n\n');

    if (path === '/quiet') {
        /* Never calls end(), as many SSE applications. */
        return;
    }

    if (path === '/noisy') {
        const timer = setInterval(() => res.write('data: tick\n\n'), 50);

        res.on('close', () => clearInterval(timer));
        return;
    }

    if (path === '/ignore') {
        /* Does not look at "close", and expects its calls to work. */
        let n = 0;

        const timer = setInterval(() => {
            const ret = res.write('data: tick\n\n', () => {
                if (++n === 20) {
                    clearInterval(timer);
                    res.end('data: end\n\n', () => log(path, 'end', ret));
                }
            });
        }, 50);

        return;
    }

    if (path === '/paused') {
        /* Reads a part of the body, and ends the response itself. */
        req.once('data', () => req.pause());
        res.on('close', () => {
            setImmediate(() => {
                res.end();
                log(path, 'end');
            });
        });
        return;
    }

    if (path === '/throws') {
        res.on('close', () => {
            throw new Error('a listener fails');
        });
        process.on('uncaughtException', (err) => log(path, err.message));
        return;
    }

    if (path === '/body') {
        /* Reads the body slowly, and the client has left. */
        let size = 0;

        (async () => {
            for await (const chunk of req) {
                size += chunk.length;
                await new Promise((resolve) => setTimeout(resolve, 50));
            }

            log(path, 'body', size);
        })();

        return;
    }

    setTimeout(() => res.end('data: end\n\n'), 1000);
}).listen(8080);
