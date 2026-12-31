<?php

function send($data)
{
    echo $data;
    ob_get_level() && ob_flush();
    flush();
}

$path = $_SERVER['QUERY_STRING'];

send("data: hello\n\n");

for ($i = 0; $i < 60 && !connection_aborted(); $i++) {
    usleep(50000);

    if ($path == 'noisy') {
        send("data: tick\n\n");

    } else {
        flush();
    }
}

$status = connection_status();

send("data: end\n\n");

error_log("$path aborted=" . connection_aborted() . " status=$status after "
          . ($i < 60 ? 'some' : 'all'));
