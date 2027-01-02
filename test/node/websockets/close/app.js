
server = require('http').createServer(function() {});
webSocketServer = require('websocket').server;

server.listen(8080, function() {});

var wsServer = new webSocketServer({
    closeTimeout: 2000,
    httpServer: server,
});

wsServer.on('request', function(request) {
    var connection = request.accept(null);

    connection.on('message', function() {
        connection.close(1000, 'bye');
    });

    connection.on('close', function(code, description) {
        console.error('close event ' + code + ' ' + description);
    });
});
