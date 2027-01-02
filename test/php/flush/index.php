<?php
header('X-Flush: 1');
header('X-OB-Level: ' . ob_get_level());

if (isset($_GET['part1'])) {
    echo 'part1;';
}

flush();

$sent = headers_sent() ? 'true' : 'false';

/* Wait for the file that the test creates.  The wait has an end, so a test
   that fails does not leave the worker behind. */
$until = isset($_GET['until']) ? (string) $_GET['until'] : '';
$end = microtime(true) + 40;

while ($until !== '' && !file_exists($until) && microtime(true) < $end) {
    usleep(20000);
    clearstatcache();
}

echo "part2;headers_sent=$sent;";

flush();

echo 'part3;';
?>
