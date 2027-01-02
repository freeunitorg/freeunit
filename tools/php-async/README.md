# PHP TrueAsync experiment (Phase 0)

This directory holds the Phase 0 build harness for the experiment described in
`docs/php-async-trueasync.md`: build the FreeUnit PHP module against a PHP
TrueAsync tree (php-src + `ext/async`) and run the existing PHP tests in serial
mode.  Phase 0 only proves the build and that nothing regresses.  No async code
runs yet (the reactor is not driven, requests are still handled one at a time).

This is an experiment, gated entirely by running the script by hand.  It does
not touch the stock build: `./configure php` and the shipped module are
unchanged, and nothing here is wired into CI or the default `make`.

## Run

    # as root, once, for the build dependencies
    tools/php-async/build-trueasync.sh deps

    # the rest (clone, build PHP into a prefix, build the module, test)
    tools/php-async/build-trueasync.sh all

See the header of `build-trueasync.sh` for the individual stages and the
environment variables (`WORKDIR`, `PHP_SRC_BRANCH`, `EXT_BRANCH`, `JOBS`).

## Notes

- Base: php-src branch `true-async-fpm` (carries the `--enable-async-request-switch`
  engine hook) with `ext/async` from https://github.com/true-async/php-async .
- PHP is built with `--enable-embed` so the FreeUnit module can link libphp, and
  installed into `$WORKDIR/prefix`.  The module is built with
  `./configure php --config=$WORKDIR/prefix/bin/php-config`.
- libuv 1.49 or newer is recommended; 1.45 is the minimum; 1.45 through 1.48 has
  an io_uring crash under load, so once the reactor is actually driven (Phase 1
  and later) run with `UV_USE_IO_URING=0` if stuck on 1.48.
- Requires PHP 8.6+; the branch provides it.

## Phase 0 result (first run)

Ran on Ubuntu 24.04, 4 cores, libuv 1.48.0, against php-src `true-async-fpm`
(`53cbea3f`) with `ext/async` (`1110866`).

- Build: PASS. PHP 8.6.1-dev builds with `cli embed phpdbg` and the banner
  `NTS TrueAsync ABI v0.28.0`; `php -m` lists `true_async`.
- Module: PASS. `build/lib/unit/modules/php.unit.so` links against the embed
  libphp (with `--lib-path`) and unitd loads it (`module: php 8.6.1-dev`).
- PHP tests, serial mode: 86 passed, 6 skipped, 5 failed, 5 errors
  (`test/test_php_application.py`, `test/test_php_server_variables.py`).

The failures are one root cause: a PHP application worker does not exit on
shutdown.  Every failing case is a teardown that waited 60 s for an app
("prototype") process to leave and then gave up (for example
`test_php_application_disable_functions_{space,user,nonexistent}`, which stop or
reconfigure the app).  The TrueAsync CLI exits in about 8 ms, so this is
specific to the long-lived embed worker: `ext/async` is compiled into every
worker and auto-enabled (`extension_loaded("true_async") === true`), and its
reactor or reactor-owned threads keep the process alive past worker stop.

This confirms the "Lifecycle" section of `docs/php-async-trueasync.md`: the
module must drive graceful shutdown and call `ZEND_ASYNC_REACTOR_QUIESCE()`
before `php_module_shutdown()`, and this is needed even in serial mode, not only
once concurrency is added.  Simply compiling in `ext/async` is not transparent
to the embed SAPI.  Normal request handling, by contrast, is unaffected (the 86
passing tests include the request, query-string, rewritten-path and
server-variables cases).
