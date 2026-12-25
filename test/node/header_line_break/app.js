
require('http').createServer(function (req, res) {
    res.setHeader('X-Value', 'a\r\nb');
    res.setHeader('X-List', ['a', 'b\nc']);
    res.setHeader('X-Nul', 'a\0b');
    res.setHeader('X-Latin1', 'a\u010ab');
    res.setHeader('X-Na\nme', '1');

    const later = Buffer.from('a b');
    res.setHeader('X-Later', later);
    later[1] = 10;

    res.end();
}).listen(8080);
