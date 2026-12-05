<?php
/* A script that ignores the false result of unit_handle_request(). */
register_shutdown_function(function () {
    error_log('worker: ignore_false shutdown ran');
});

while (true) {
    unit_handle_request(function () { echo getmypid(); });
}
