
require('http').createServer(function (req, res) {
    res.setHeader('Set-Cookie', 'a=1');
    res.appendHeader('set-cookie', ['b=2', 'c=3']);

    const same = res.appendHeader('X-New', '1') === res;

    res.end(String(same));
}).listen(8080);
