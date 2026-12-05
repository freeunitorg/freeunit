<?php
/*
 * A classic script: the worker functions outside worker mode.
 */
$names = ['unit_handle_request', 'unit_is_worker', 'unit_finish_request',
          'unit_request_headers', 'unit_response_headers'];

$out = ['exists' => array_map('function_exists', $names)];

if (!in_array(false, $out['exists'], true)) {
    header('X-Classic: 1');

    $out['is_worker'] = unit_is_worker();
    $out['request_headers'] = unit_request_headers();
    $out['response_headers'] = unit_response_headers();

    try {
        unit_handle_request(function () {});
        $out['handle'] = 'no exception';

    } catch (Throwable $e) {
        $out['handle'] = get_class($e) . ': ' . $e->getMessage();
    }
}

echo json_encode($out);

$finished = function_exists('unit_finish_request') && unit_finish_request();

echo 'after finish';

error_log('classic: finish ' . var_export($finished, true));
