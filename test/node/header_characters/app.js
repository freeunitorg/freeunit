
require('http').createServer(function (req, res) {
    const refused = (name, value) => {
        try {
            res.setHeader(name, value);
            return 'set';

        } catch (e) {
            return e.name;
        }
    };

    const body = [
        refused('X-Value', 'a\r\nX-Other: 1'),
        refused('X-List', ['a', 'b\nX-Other: 1']),
        refused('X-Name: a\r\nX-Other', '1'),
    ];

    res.end(body.join(' '));
}).listen(8080);
