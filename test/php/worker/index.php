<?php
/*
 * The worker script of test_php_worker.py.  It boots once, then serves
 * every request through unit_handle_request().  The "do" query argument
 * picks the action; the default prints the state of the request as JSON.
 */

$_ENV['WORKER_BOOT'] = 'boot';

/*
 * The descriptors of PHP's temporary files, such as the file of a request
 * body over 16 KiB.  Other descriptors come and go with libunit.
 */
function tmp_fds(): ?int
{
    if (!is_dir('/proc/self/fd')) {
        return null;
    }

    $prefix = rtrim(ini_get('upload_tmp_dir') ?: sys_get_temp_dir(), '/')
              . '/php';
    $n = 0;

    foreach (scandir('/proc/self/fd') as $fd) {
        $link = @readlink("/proc/self/fd/$fd");

        if ($link !== false && str_starts_with($link, $prefix)) {
            $n++;
        }
    }

    return $n;
}

function static_counter(): int
{
    static $n = 0;

    return ++$n;
}

function static_kept(): int
{
    static $n = 0;

    return ++$n;
}

class StaticMethods
{
    public static function count(): int
    {
        static $n = 0;

        return ++$n;
    }
}

class StaticChild extends StaticMethods
{
}

class OtherStatic
{
    public static function count(): int
    {
        static $n = 0;

        return ++$n;
    }
}

class StaticDestructor
{
    // Calls the function whose static variable holds this object.
    public function __destruct()
    {
        static_object(false);
    }
}

function static_object(bool $create): bool
{
    static $object = null;

    $found = $object !== null;

    if ($create) {
        $object = new StaticDestructor();
    }

    return $found;
}

$count = 0;
$prev_tmp = null;
$held = null;

$boot = [
    'pid' => getmypid(),
    'is_worker' => unit_is_worker(),
    'script_filename' => $_SERVER['SCRIPT_FILENAME'] ?? null,
    'document_root' => $_SERVER['DOCUMENT_ROOT'] ?? null,
    'request_headers' => unit_request_headers(),
    'response_headers' => unit_response_headers(),
    'finish' => unit_finish_request(),
];

$handler = static function () use (&$count, &$prev_tmp, &$held, $boot): void {
    // The state of the response before this handler touched it.
    $start = [
        'headers_list' => headers_list(),
        'code' => http_response_code(),
        'ob_level' => ob_get_level(),
        'headers_sent' => headers_sent(),
    ];

    $count++;

    header('X-Pid: ' . getmypid());
    header('X-Count: ' . $count);

    switch ($_GET['do'] ?? 'info') {
    case 'info':
        $input = file_get_contents('php://input');
        $fds = is_dir('/proc/self/fd') ? count(scandir('/proc/self/fd'))
                                       : null;

        echo json_encode([
            'pid' => getmypid(),
            'count' => $count,
            'boot' => $boot,
            'start' => $start,
            'get' => $_GET,
            'post' => $_POST,
            'cookie' => $_COOKIE,
            'files' => array_keys($_FILES),
            'request' => $_REQUEST,
            'server' => [
                'REQUEST_METHOD' => $_SERVER['REQUEST_METHOD'] ?? null,
                'REQUEST_URI' => $_SERVER['REQUEST_URI'] ?? null,
                'HTTP_X_CUSTOM' => $_SERVER['HTTP_X_CUSTOM'] ?? null,
                'HTTP_COOKIE' => $_SERVER['HTTP_COOKIE'] ?? null,
                'PHP_AUTH_USER' => $_SERVER['PHP_AUTH_USER'] ?? null,
                'PHP_AUTH_PW' => $_SERVER['PHP_AUTH_PW'] ?? null,
                'LEAK' => $_SERVER['LEAK'] ?? null,
            ],
            'env_boot' => $_ENV['WORKER_BOOT'] ?? null,
            'session_set' => isset($_SESSION),
            // A large body is checked by its length only.
            'input' => strlen($input) <= 1024 ? $input : null,
            'input_len' => strlen($input),
            'streams' => count(get_resources('stream')),
            'fds' => $fds,
            'tmp_fds' => tmp_fds(),
            'mem' => memory_get_usage(),
            'filter_get' => function_exists('filter_input')
                            ? filter_input(INPUT_GET, 'a') : 'nofilter',
            'prev_tmp_exists' => $prev_tmp !== null ? file_exists($prev_tmp)
                                                    : null,
            'precision' => ini_get('precision'),
            'put' => getenv('WORKER_PUT'),
        ]);
        break;

    case 'hold':
        // A framework that keeps the request object keeps php://input.
        $held = fopen('php://input', 'r');
        echo strlen(stream_get_contents($held));
        break;

    case 'drop':
        $held = null;
        echo 'dropped';
        break;

    case 'rewrite':
        output_add_rewrite_var($_GET['name'], $_GET['value']);
        echo '<form action="/f"></form>';
        break;

    case 'stat':
        // The answer of the last stat() must not outlive the request.
        echo json_encode([file_exists($_GET['file']),
                          @filesize($_GET['file'])]);
        break;

    case 'limit':
        if (isset($_GET['n'])) {
            set_time_limit((int) $_GET['n']);
        }

        echo ini_get('max_execution_time');
        break;

    case 'statics':
        if (isset($_GET['reset'])) {
            $reset = unit_reset_statics(
                ['staticm', 'StaticC'],
                ['static_kept' => 1]
            );
        }

        echo json_encode([
            'reset' => $reset ?? null,
            'function' => static_counter(),
            'kept' => static_kept(),
            'method' => StaticMethods::count(),
            'child' => StaticChild::count(),
            'other' => OtherStatic::count(),
            'object' => static_object(true),
        ]);
        return;

    case 'savehandler':
        if (isset($_GET['set'])) {
            session_set_save_handler(new SessionHandler(), false);
        }

        session_start();
        $_SESSION['n'] = ($_SESSION['n'] ?? 0) + 1;

        echo ini_get('session.save_handler'), ' ', $_SESSION['n'];
        break;

    case 'form':
        echo '<form action="/f"></form>';
        break;

    case 'iniset':
        ini_set('precision', '5');
        putenv('WORKER_PUT=put');
        echo 'set';
        break;

    case 'leak':
        // Data that must not reach the next request.
        $_SERVER['LEAK'] = 'leaked';
        $_GET['leaked'] = '1';
        $_POST['leaked'] = '1';
        $_COOKIE['leaked'] = '1';
        $_REQUEST['leaked'] = '1';
        $_FILES['leaked'] = '1';
        $_SESSION['leaked'] = '1';

        header('X-Leak: 1');
        header('Content-Type: text/plain');
        http_response_code(404);

        echo 'leak';
        break;

    case 'flush':
        // The body of test/php/flush/index.php.
        header('X-Flush: 1');
        header('X-OB-Level: ' . ob_get_level());

        if (isset($_GET['part1'])) {
            echo 'part1;';
        }

        flush();

        $sent = headers_sent() ? 'true' : 'false';

        sleep(isset($_GET['sleep']) ? (int) $_GET['sleep'] : 0);

        echo "part2;headers_sent=$sent;";

        flush();

        echo 'part3;';
        break;

    case 'finish':
        echo 'first;';
        $a = unit_finish_request();
        echo 'second;';
        $b = unit_finish_request();

        error_log('worker: finish ' . var_export($a, true) . ' '
                  . var_export($b, true) . ' ' . $_SERVER['REQUEST_METHOD']);

        sleep((int) ($_GET['sleep'] ?? 0));
        break;

    case 'fcgi':
        echo 'first;';
        $a = fastcgi_finish_request();
        echo 'second;';
        $b = fastcgi_finish_request();

        error_log('worker: fcgi ' . var_export($a, true) . ' '
                  . var_export($b, true) . ' ' . $_SERVER['REQUEST_METHOD']);

        sleep((int) ($_GET['sleep'] ?? 0));
        break;

    case 'finparse':
        // After the finish the request data of PHP must not point into
        // the released request.  request_parse_body() reads its content
        // type (PHP 8.4 and later).
        echo 'first;';
        unit_finish_request();

        $parse = 'none';

        if (function_exists('request_parse_body')) {
            try {
                request_parse_body();
                $parse = 'parsed';

            } catch (Throwable $e) {
                $parse = get_class($e) . ': ' . $e->getMessage();
            }
        }

        header('Location: /x');

        error_log('worker: finparse ' . $parse . '; '
                  . http_response_code());
        break;

    case 'obstart':
        // The buffer stays open: the end of the request must flush it.
        ob_start();
        echo 'buffered';
        break;

    case 'session':
        if (!extension_loaded('session')) {
            echo 'no session';
            break;
        }

        session_start();
        $_SESSION['n'] = ($_SESSION['n'] ?? 0) + 1;

        echo session_id(), ' ', $_SESSION['n'];
        break;

    case 'sid':
        if (isset($_GET['start'])) {
            session_start();
        }

        echo defined('SID') ? 'SID=' . SID : 'undefined';
        break;

    case 'upload':
        $f = $_FILES['f'] ?? null;
        $prev_tmp = $f['tmp_name'] ?? null;

        echo json_encode([
            'name' => $f['name'] ?? null,
            'size' => $f['size'] ?? null,
            'uploaded' => $prev_tmp !== null && is_uploaded_file($prev_tmp),
        ]);
        break;

    case 'nested':
        try {
            unit_handle_request(function () {});
            echo 'no exception';

        } catch (Throwable $e) {
            echo get_class($e), ': ', $e->getMessage();
        }

        break;

    case 'headers':
        header('X-A: 1');

        echo json_encode([
            'request_headers' => unit_request_headers(),
            'response_headers' => unit_response_headers(),
        ]);
        break;

    case 'big':
        echo str_repeat('x', (int) $_GET['n']);
        break;
    }
};

while (unit_handle_request($handler)) {
}

error_log('worker: loop ended after ' . $count . ' requests');
