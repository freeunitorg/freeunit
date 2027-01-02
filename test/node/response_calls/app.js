
require('http').createServer(function (req, res) {
    switch (req.url) {
    case '/chain':
        res.setHeader('X-Name', '1').end('ok');
        return;

    case '/no-reason':
        res.writeHead(200, undefined, {'X-Name': '1'});
        break;

    case '/array':
        res.setHeader('x-name', 'old');
        res.writeHead(200, ['X-Name', '1', 'Set-Cookie', 'a=1',
                            'Set-Cookie', 'b=2']);
        break;

    case '/prototype':
        res.removeHeader('constructor');
        res.setHeader('Constructor', '1');
        res.setHeader('__proto__', '2');
        res.setHeader('X-Name', '3');
        break;
    }

    res.end('ok');
}).listen(8080);
