<?php
try {
    unit_handle_request('no_such_function');

} catch (Throwable $e) {
    error_log('worker: ' . get_class($e));
}

while (unit_handle_request(function () { echo 'ok'; })) {
}
