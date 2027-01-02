# Experimental concurrent PHP via TrueAsync (design)

Status: proposal / experiment.  Not built by default, not for production.

This document scopes an optional mode in which one FreeUnit PHP application
worker serves several requests at once, cooperatively, using the PHP TrueAsync
engine and its `ext/async` extension.  It is written so the work can be judged
before any of it ships, and so a prototype can be built behind a configure flag
without touching the stock PHP module.

Links:

- TrueAsync extension: https://github.com/true-async/php-async
- TrueAsync php-src (engine patch): https://github.com/true-async/php-src
- RFC: https://github.com/true-async/php-true-async-rfc
- Upstream FPM worker-mode branch that this mirrors:
  https://github.com/true-async/php-src/tree/true-async-fpm


## Problem

A FreeUnit PHP worker handles one request at a time per libunit context
(`nxt_php_request_handler()` in `src/nxt_php_sapi.c` runs to completion before
the next request).  Concurrency comes from more processes (`processes`) and OS
threads (libunit contexts, `nxt_unit_run_shared()`).  For I/O bound PHP (a
request that spends most of its time waiting on a database, an HTTP upstream or
a file), a process or thread sits idle while it waits, so throughput is capped
by the process and thread count, and each unit of concurrency costs a full
process or an OS thread.

Cooperative coroutines let one worker interleave many such requests on one OS
thread: when a request blocks on I/O, another request runs.  This is the model
PHP TrueAsync adds to the engine, and the model the upstream
`true-async-fpm` branch exposes for PHP-FPM.


## What TrueAsync is

Two separate pieces, both required:

1. An engine patch to php-src (branch `true-async-api`; the per-request switch
   used here is on `true-async-fpm`).  It adds `Zend/zend_async_API.h`, the
   "TrueAsync ABI" (version string `"TrueAsync ABI v0.28.0"` at the time of
   writing).  The ABI is not a single vtable: the engine exposes global
   function pointers `zend_async_*_fn` that a provider fills in through
   register functions (`zend_async_scheduler_register()`,
   `zend_async_reactor_register()`, `zend_async_io_register()`,
   `zend_async_socket_listening_register()`, `zend_async_thread_pool_register()`,
   `zend_async_pool_api_register()`, `zend_async_fork_register()`).  User and
   embedder code drives it through `ZEND_ASYNC_*` macros
   (`ZEND_ASYNC_SPAWN()`, `ZEND_ASYNC_SUSPEND()`, `ZEND_ASYNC_NEW_POLL_PROXY_EVENT()`,
   and so on).

2. The `ext/async` extension (https://github.com/true-async/php-async,
   about 1.5 MB of C).  It implements and registers all of the above: a libuv
   reactor (`libuv_reactor.c`), a scheduler (`scheduler.c`), coroutines, Scope,
   Future, Channel, Pool, TaskGroup, ThreadPool, a filesystem watcher, and
   around seventy async-aware standard functions (DNS, sockets, streams, cURL,
   PDO, mysqli, pgsql).  Those functions suspend the coroutine instead of
   blocking the thread, which is where the concurrency win comes from.

Dependencies: PHP 8.6 or newer, and libuv 1.49 or newer (1.45 minimum; libuv
1.45 through 1.48 has an io_uring crash under load, see the extension README).


## Per-request state, the core problem

Interleaving requests in one interpreter means several requests share the same
process globals.  TrueAsync handles this with a request-switch hook, compiled in
with `--enable-async-request-switch` (guarded by `ZEND_ASYNC_REQUEST_SWITCH` in
`Zend/zend_async_API.h`):

- Each request runs in its own Scope marked as a "request scope".
- The embedder sets one process-wide handler,
  `zend_async_request_switch_handler`, of type
  `void (*)(zend_async_scope_t *from, zend_async_scope_t *to)`, before the
  scheduler starts.
- The scheduler calls `zend_async_request_scope_enter(coroutine)` before a
  coroutine runs; when the request scope changes, the engine swaps the core
  per-request state (superglobals, output buffers, INI, error and exception
  handlers, shutdown functions) and then calls the embedder handler so the SAPI
  can swap its own per-request state.
- When a request ends the SAPI calls `zend_async_request_scope_forget(scope)`.

The handler must not suspend or throw, and must not dereference `from` (it may
already be freed); it only flips the active per-request pointer.  For FreeUnit
that pointer is the current `nxt_php_run_ctx_t` and `SG(server_context)` set in
`nxt_php_request_handler()`.


## Why this fits FreeUnit

The hard part of embedding a coroutine engine next to libunit is running two
event loops.  FreeUnit already solves it: libunit is built to be driven from an
external loop, and the tree already contains a working libunit-on-libuv bridge.

libunit (`src/nxt_unit.h`) exposes:

- `nxt_unit_process_port_msg(ctx, port)`, a non-blocking "process one message"
  call for an integration that drives its own event loop, plus an accessor for
  the delay in milliseconds before the next call.
- `add_port` and `remove_port` callbacks that hand the integration each port and
  its file descriptor (`in_fd`, and the context's `shared_port_fd` /
  `shared_queue_fd`).
- `nxt_unit_run_once()` for the same purpose.

The Node.js module (`src/nodejs/unit-http/unit.cpp`) uses exactly this: in
`add_port` it calls `uv_poll_init(loop, &poll, port->in_fd)` and
`uv_poll_start(UV_READABLE, read_callback)`, and `read_callback` calls
`nxt_unit_process_port_msg()`; a `uv_timer` covers the retry delay; `remove_port`
stops the poll.  The Python module integrates the same way into asyncio
(`src/python/nxt_python_asgi.c`).

So the reactor bridge is a known, in-tree pattern.  The PHP module already boots
once and loops (`nxt_unit_init()` then `nxt_unit_run()` in `src/nxt_php_sapi.c`),
and already keeps per-request state in `nxt_php_run_ctx_t`; the async mode
reuses all of that.


## Design

### Build

A new configure path builds the PHP module against a TrueAsync php-src tree
(PHP 8.6+ with `--enable-async --enable-async-request-switch`, with `ext/async`
compiled in) and links libuv.  It is strictly opt in and does not change the
stock `./configure php` path.  Stock PHP keeps the current serial module with no
new dependency.

### Reactor bridge

Do not drive libuv directly and do not add libuv to FreeUnit's own reactor
(`nxt_event_engine`).  The reactor belongs to `ext/async`.  FreeUnit only feeds
it the libunit port descriptors, through the stable ABI rather than through
libuv internals:

- Register a libunit context that reports ports through `add_port` /
  `remove_port`.
- For each port, run a small acceptor coroutine that awaits readability with
  `ZEND_ASYNC_NEW_POLL_PROXY_EVENT(port->in_fd, ASYNC_READABLE)` and then calls
  `nxt_unit_process_port_msg(ctx, port)`.
- Use the poll-proxy event (watch a descriptor owned by someone else) rather
  than `uv_poll` so the bridge does not assume the reactor is libuv.  A direct
  `uv_poll_init` into the `ext/async` loop, as the Node module does, is a
  fallback if the loop handle is exported.

### Coroutine per request

In the libunit request handler, instead of running the script inline, spawn a
coroutine with `ZEND_ASYNC_SPAWN` (in a fresh request scope) that executes the
PHP script for that request.  The response still goes back through libunit over
shared memory, unchanged.  The request/response transport is not rewritten; the
async win is only on the application's own outbound I/O through the async-aware
functions in `ext/async`.

### Request-state isolation

Set `zend_async_request_switch_handler` once at module start.  Give each request
coroutine a request scope.  In the handler, swap the FreeUnit per-request state
(`SG(server_context)` / `nxt_php_run_ctx_t`) to match the entering request;
the engine swaps the core PHP per-request state itself.  Call
`zend_async_request_scope_forget()` when a request completes.

### Lifecycle

Start the scheduler and reactor at worker start (`async_scheduler_startup()`,
`async_scheduler_launch()`, see `ext/async/scheduler.h`).  On worker quit, run
`start_graceful_shutdown()`, drain in-flight coroutines, and call
`ZEND_ASYNC_REACTOR_QUIESCE()` before `php_module_shutdown()`.

### Configuration

Add a per-application concurrency setting (a working name is `concurrency`),
next to `processes` and `threads`.  A value of 1, or a stock-PHP build, keeps
the current serial behaviour.


## Non-goals

- No libuv dependency in FreeUnit's own reactor.
- No change to the request/response transport (libunit shared memory stays).
- No attempt to make the stock PHP module concurrent; this is a separate,
  opt-in build.


## Risks and known limits

- Maturity.  The TrueAsync ABI is v0 (0.28.0 at writing), labelled
  experimental, needs PHP 8.6+ (not yet a stable PHP release) and is not in core
  PHP (RFC stage).  For an LTS fork this must stay opt in and must never be the
  default.
- Branch dependency.  Concurrent requests need the engine's request-switch hook,
  which lives on the experimental `true-async-fpm` php-src branch, not only on
  `true-async-api`.
- The win needs async I/O end to end.  A blocking call (a non-async driver)
  blocks every coroutine in the worker.
- Inherited semantics, documented by the upstream FPM worker mode and to be
  pinned by tests here:
  - `max_execution_time` is not enforced in this mode; `request_terminate_timeout`
    is, per request.
  - `static` variables and static properties are not isolated per request.
  - A coroutine that outlives its request runs with no request state, or with
    another request's state.
  - On a fatal error, output from the script's own shutdown functions does not
    reach the response.
  These extend FreeUnit's existing cross-request reuse hazards; the isolation
  tests in `test/test_php_application.py` (the worker-reuse cases) are the
  starting point for covering them.
- libuv.  Pin 1.49 or newer; 1.45 through 1.48 has an io_uring crash under load.
- Overlap with "TrueAsync Server" (https://github.com/true-async/server), which
  embeds an HTTP server in PHP directly.  The case for a FreeUnit mode instead is
  the shared router, configuration API, process isolation and multi-language
  story; worth stating explicitly before investing.


## Plan

- Phase 0 (feasibility, this change): a reproducible build of the FreeUnit PHP
  module against a TrueAsync php-src tree with `ext/async` loaded, running the
  existing PHP tests in serial mode (coroutines off).  Proves the build and that
  nothing regresses before any async code is written.  See
  `tools/php-async/build-trueasync.sh` and its result in
  `tools/php-async/README.md`.  First run: the build and the module link cleanly
  against PHP 8.6.1-dev (TrueAsync ABI v0.28.0), and 86 of the PHP tests pass;
  the failures are all one issue, a PHP worker that does not exit on shutdown
  because the always-present reactor keeps it alive, which makes the Lifecycle
  work above (graceful shutdown plus `ZEND_ASYNC_REACTOR_QUIESCE()`) a Phase 1
  prerequisite rather than a later nicety.
- Phase 1: the reactor bridge (acceptor coroutine over `nxt_unit_process_port_msg`),
  still one request at a time.  Proves the loop integration.

  Phase 1 findings (first pass, serial worker, no bridge yet):

  - The reactor already works inside a FreeUnit PHP worker.  `php_execute_script()`
    drives the scheduler after the request script
    (`ZEND_ASYNC_RUN_SCHEDULER_AFTER_MAIN` in php-src `main/main.c`), so a plain
    request and an async timer request both complete unchanged: measured `usleep`
    through the reactor returns correctly, and a non-async request is unaffected.
    No coroutine-per-request code was needed for this; the engine's own
    after-main scheduler pass covers a single request.
  - Only process events hang.  A request that runs `exec()` (or any
    process-spawning call: `system`, `proc_open`, backticks) never returns.  A
    backtrace of the worker shows it parked in `libuv_reactor_execute()` ->
    `uv_run()` -> `epoll_pwait(timeout=-1)` forever (ext/async
    `libuv_reactor.c`), waiting for a child-exit notification that never arrives.
  - Root cause: SIGCHLD ownership.  The FreeUnit application process reaps its
    own children (`nxt_proto_sigchld_handler()` does `waitpid(-1, ..., WNOHANG)`
    in `src/nxt_application.c`) and the event engine blocks signals for its own
    delivery, so libuv's process watcher never sees the child exit.  The request
    coroutine that awaits the process event is never resumed.  The same single
    stuck handle is also why the worker does not exit on shutdown, so this is one
    bug, not two, and it explains every Phase 0 failure (all on the `time_exec`
    app, which calls `exec('pwd')`).
  - Direction: in an async-mode worker the reactor must own SIGCHLD, through the
    ABI's `zend_async_sigaction` hook (its contract is that returning true hands
    delivery to the reactor), so libuv's children are not reaped by FreeUnit;
    alternatively gate async process functions off in this mode, or test whether
    libuv 1.49 or newer avoids it.  This is a signal-ownership change in the
    worker and needs its own review; it is the first real task of Phase 1 before
    the acceptor-coroutine bridge for concurrency.
- Phase 2: coroutine per request plus the request-switch handler.  Real
  concurrency, plus isolation tests.
- Phase 3: graceful shutdown and quiesce, the configuration option, and
  benchmarks of I/O bound coroutines against OS threads.
