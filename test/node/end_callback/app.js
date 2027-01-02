
require('http').createServer(function (req, res) {
    res.end(() => console.error('end callback'));
}).listen(8080);
