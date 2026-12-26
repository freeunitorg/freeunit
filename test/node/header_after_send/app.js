
require('http').createServer(function (req, res) {
    if (req.url === '/head') {
        res.writeHead(200);
        res.setHeader('X-Late', '1');
        res.end('ok');
        return;
    }

    res.flushHeaders();
    res.setHeader('X-Late', '1');
    res.end('ok');
}).listen(8080);
