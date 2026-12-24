<?php
/*
 * The worker script of test_php_worker_session_handler_boot().  It sets a
 * session save handler before the loop.  The answer is the value of
 * "session.save_handler", the name of the handler that wrote the session and
 * the number of its writes.
 */

if (!extension_loaded('session')) {
    while (unit_handle_request(function () { echo '"no session"'; })) {
    }

    return;
}

$log = [];

final class Handler extends SessionHandler
{
    private int $writes = 0;

    public function __construct(private string $name)
    {
    }

    public function write(string $id, string $data): bool
    {
        global $log;

        $log = [$this->name, ++$this->writes];

        return parent::write($id, $data);
    }
}

$writes = 0;

if (getenv('HANDLER') === 'object') {
    session_set_save_handler(new Handler('boot'), false);

} else {
    @session_set_save_handler(
        fn($path, $name) => true,
        fn() => true,
        fn($id) => '',
        function ($id, $data) use (&$writes) {
            global $log;

            $log = ['boot', ++$writes];

            return true;
        },
        fn($id) => true,
        fn($lifetime) => 0
    );
}

while (unit_handle_request(function () {
    global $log;

    $log = [];

    if (isset($_GET['set'])) {
        session_set_save_handler(new Handler('request'), false);
    }

    if (isset($_GET['files'])) {
        ini_set('session.save_handler', 'files');
    }

    session_start();
    $_SESSION['t'] = hrtime(true);
    session_write_close();

    if (isset($_GET['exit'])) {
        exit('exit');
    }

    echo json_encode([ini_get('session.save_handler'), ...$log]);
})) {
}
