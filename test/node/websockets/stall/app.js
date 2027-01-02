
fs = require('fs');
server = require('http').createServer(function() {});
webSocketServer = require('websocket').server;

server.listen(8080, function() {});

var wsServer = new webSocketServer({
    maxReceivedMessageSize: 0x1000000000,
    maxReceivedFrameSize: 0x1000000000,
    fragmentOutgoingMessages: false,
    fragmentationThreshold: 0x1000000000,
    httpServer: server,
});

wsServer.on('request', function(request) {
    var connection = request.accept(null);

    connection.on('message', function(message) {
        if (message.type === 'utf8' && message.utf8Data === 'stall') {
            /*
             * Block the event loop, so libunit reads nothing from the port
             * queue while the router fills it.
             */
            var gate = process.env.UNIT_TEST_STALL_GATE;
            if (!gate) {
                throw new Error('UNIT_TEST_STALL_GATE is not set');
            }
            var pause = new Int32Array(new SharedArrayBuffer(4));

            /* Only a fallback: the test releases the gate. */
            var end = Date.now() + 600000;

            fs.writeFileSync(gate + '.started', '');

            while (!fs.existsSync(gate + '.release') && Date.now() < end) {
                Atomics.wait(pause, 0, 0, 10);
            }

            if (!fs.existsSync(gate + '.release')) {
                throw new Error('stall gate not released');
            }

            return;
        }

        if (message.type === 'utf8') {
            connection.send(message.utf8Data);
        } else if (message.type === 'binary') {
            connection.send(message.binaryData);
        }
    });

    connection.on('close', function(r) {});
});
