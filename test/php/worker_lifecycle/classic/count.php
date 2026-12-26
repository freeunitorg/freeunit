<?php
/* A classic script: a new PHP request starts "$count" from zero. */
$count = ($count ?? 0) + 1;

header('X-Pid: ' . getmypid());
header('X-Count: ' . $count);
