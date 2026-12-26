
require('http').createServer(function (req, res) {
    res.flushHeaders();
    res.setHeader('X-Late', '1');
    res.end('ok');
}).listen(8080);
