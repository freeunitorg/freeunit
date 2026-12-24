
/* The body is larger than the "shm" limit of the test. */
const body = Buffer.alloc(32 * 1024 * 1024, 'A');

require('http').createServer(function (req, res) {
    res.writeHead(200, {'Content-Type': 'application/octet-stream'});

    if (req.url === '/end') {
        console.error('write returned ' + res.write(body));
        res.end();
        return;
    }

    const name = req.url.slice(1);

    res.on('drain', function () {
        console.error('drain ' + name);
        res.end('end');
    });

    console.error(name + ' returned '
                  + res.write(name === 'large' ? body : 'small'));
}).listen(8080);
