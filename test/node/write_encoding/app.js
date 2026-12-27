
require('http').createServer(function (req, res) {
    const encoding = req.headers['x-encoding'];
    const strings = ['ab\u00e9', '\u00e9c'];

    res.writeHead(200, {
        'Content-Type': 'application/octet-stream',
        'Content-Length': Buffer.byteLength(strings.join(''), encoding),
    });
    res.write(strings[0], encoding);
    res.end(strings[1], encoding);
}).listen(8080);
