
require('http').createServer(function (req, res) {
    const calls = [];

    res.on('error', function (err) {
        console.error('error event: ' + err.message);
    });

    res.end('end');

    const ret = res.write('late', function (err) {
        calls.push(err ? err.message : 'no error');
    });

    setTimeout(function () {
        console.error('write returned ' + ret + ', callbacks: ' + calls);
    }, 100);
}).listen(8080);
