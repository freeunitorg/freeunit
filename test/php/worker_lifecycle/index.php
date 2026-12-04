<?php
/*
 * Worker script of the lifecycle tests.  The action is the "do" query
 * argument.  Each response carries the pid and the number of requests this
 * process handled, so a test sees when the worker is replaced.
 *
 * WORKER_BOOT_SLEEP: microseconds to sleep before the loop starts.
 * WORKER_MAX:        leave the loop after this many requests.
 * WORKER_GAP:        run code between two requests.
 */

$count = 0;

if (($d = (int) getenv('WORKER_BOOT_SLEEP')) > 0) {
    usleep($d);
}

$handler = static function () use (&$count): void {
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
        // Burn CPU: the execution timer counts CPU time, not sleep.
        $end = microtime(true) + (float) ($_GET['t'] ?? 1);

        while (microtime(true) < $end) {
        }

        echo 'spun';
        break;

    case 'shutdown':
        register_shutdown_function(static function (): void {
            error_log('worker: shutdown function ran');
        });

        echo 'registered';
        break;
    }
};

$max = (int) getenv('WORKER_MAX');

for ($n = 0; $max === 0 || $n < $max; $n++) {
    $ok = unit_handle_request($handler);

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
