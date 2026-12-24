<?php
/*
 * Worker script of the lifecycle tests.  The action is the "do" query
 * argument.  Each response carries the pid and the number of requests this
 * process handled, so a test sees when the worker is replaced.
 *
 * WORKER_BOOT_SLEEP:        microseconds to sleep before the loop starts.
 * WORKER_MAX:               leave the loop after this many requests.
 * WORKER_BOOT_ONCE:         a directory for marks: return at once when this
 *                           process runs the script a second time.
 * WORKER_GAP:               run code between two requests.
 * WORKER_EXCEPTION_HANDLER: set an exception handler that logs.
 * WORKER_ERROR_HANDLER:     set an error handler that throws ("throw"),
 *                           as frameworks do, or that prints ("echo").
 * WORKER_SHUTDOWN_CALL:     call unit_handle_request() from a shutdown
 *                           function.
 */

/* An exception whose report throws again. */
class BadToString extends Exception
{
    public function __toString(): string
    {
        throw new LogicException('from __toString');
    }
}

/* An output handler that throws when its buffer ends. */
function throwing_output_handler(string $message): callable
{
    return static function (string $buffer, int $phase) use ($message) {
        if ($phase & PHP_OUTPUT_HANDLER_FINAL) {
            throw new RuntimeException($message);
        }

        return $buffer;
    };
}

/* The CPU time of the process in seconds. */
function cpu_time(): float
{
    $u = getrusage();

    return $u['ru_utime.tv_sec'] + $u['ru_utime.tv_usec'] / 1e6
           + $u['ru_stime.tv_sec'] + $u['ru_stime.tv_usec'] / 1e6;
}

if (getenv('WORKER_EXCEPTION_HANDLER')) {
    set_exception_handler(static function (Throwable $e): void {
        error_log('worker: exception handler ran');
    });
}

switch (getenv('WORKER_ERROR_HANDLER')) {
case 'throw':
    set_error_handler(static function (int $no, string $str): bool {
        throw new ErrorException($str, 0, $no);
    });
    break;

case 'echo':
    set_error_handler(static function (int $no, string $str): bool {
        echo "error handler: $str;";
        return true;
    });
    break;
}

$count = 0;
$gap_throw = false;

if (getenv('WORKER_BOOT_ONCE')) {
    $mark = getenv('WORKER_BOOT_ONCE') . '/boot-' . getmypid();

    if (file_exists($mark)) {
        unlink($mark);
        return;
    }

    touch($mark);
}

if (($d = (int) getenv('WORKER_BOOT_SLEEP')) > 0) {
    usleep($d);
}

$handler = static function () use (&$count, &$gap_throw): void {
    $count++;

    header('X-Pid: ' . getmypid());
    header('X-Count: ' . $count);

    switch ($_GET['do'] ?? 'info') {
    case 'info':
        header('Content-Type: application/json');
        echo json_encode([
            'pid' => getmypid(),
            'count' => $count,
            'mem' => memory_get_usage(),
            'version' => PHP_VERSION_ID,
        ]);
        break;

    case 'opcache':
        // null: no OPcache, or its restart cannot be asked for here.
        $status = function_exists('opcache_get_status')
                  ? @opcache_get_status(false) : false;

        if ($status !== false && isset($_GET['reset'])) {
            opcache_reset();
        }

        echo json_encode([
            'pid' => getmypid(),
            'php' => PHP_VERSION_ID,
            'enabled' => $status['opcache_enabled'] ?? null,
            'pending' => $status['restart_pending'] ?? null,
            'restarts' => $status['opcache_statistics']['manual_restarts']
                          ?? null,
        ]);
        return;

    case 'exception':
        echo 'before;';
        throw new RuntimeException('boom');

    case 'oom':
        $s = str_repeat('x', 1 << 30);
        echo strlen($s);
        break;

    case 'exit':
        echo 'bye';
        exit(3);

    case 'spin':
        // Burn CPU: the execution timer counts CPU time, not sleep.  The
        // records let a test wait for the start and the end.
        error_log('worker: spin started');

        $end = microtime(true) + (float) ($_GET['t'] ?? 1);

        while (microtime(true) < $end) {
        }

        error_log('worker: spin ended');

        echo 'spun';
        break;

    case 'cpu':
        // Burn "t" seconds of CPU time, or stop after "wall" seconds of
        // wall-clock time: on a busy host a process gets less CPU time
        // than wall-clock time.
        $end = cpu_time() + (float) ($_GET['t'] ?? 1);
        $wall = microtime(true) + (float) ($_GET['wall'] ?? 3600);

        while (cpu_time() < $end && microtime(true) < $wall) {
        }

        echo 'spun';
        break;

    case 'badtostring':
        echo 'before;';
        throw new BadToString('outer');

    case 'obthrow':
        ob_start(throwing_output_handler('from the output handler'));
        echo $_GET['out'] ?? '';
        break;

    case 'gapthrow':
        // The code after this call starts a buffer that throws when the
        // next request ends the idle state.
        $gap_throw = true;
        echo 'armed';
        break;

    case 'obfatal':
        // A fatal error in an output handler, when the request ends.
        ob_start(static function (string $buffer): string {
            $s = str_repeat('x', 1 << 30);
            return $buffer . strlen($s);
        });
        echo 'in buffer';
        break;

    case 'warn':
        trigger_error('from the callable', E_USER_WARNING);
        echo 'warned';
        break;

    case 'shutdown':
        register_shutdown_function(static function (): void {
            error_log('worker: shutdown function ran');
        });

        echo 'registered';
        break;
    }
};

if (getenv('WORKER_SHUTDOWN_CALL')) {
    register_shutdown_function(static function () use ($handler): void {
        error_log('worker: shutdown call begins');

        $r = unit_handle_request($handler);

        error_log('worker: shutdown call returned ' . var_export($r, true));
    });
}

$max = (int) getenv('WORKER_MAX');

for ($n = 0; $max === 0 || $n < $max; $n++) {
    $ok = unit_handle_request($handler);

    if ($gap_throw) {
        $gap_throw = false;

        ob_start(throwing_output_handler('from the gap output handler'));
        echo 'gap buffer';
    }

    if (getenv('WORKER_GAP')) {
        // Code between two requests: no client may see its output or header.
        ob_start();
        echo 'gap output';
        ob_end_flush();
        header('X-Gap: 1');
        error_log('worker: gap ran, method='
                  . ($_SERVER['REQUEST_METHOD'] ?? 'none'));
    }

    if (!$ok) {
        break;
    }
}

error_log('worker: loop ended after ' . $count . ' requests');
