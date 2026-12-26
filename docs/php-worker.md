# PHP worker mode

In worker mode an application process runs its PHP script once and keeps
it running.  The script loads the application, then calls
`unit_handle_request()` with a callable in a loop, and each call serves one
request.  So the bootstrap (autoloader, container, configuration, routes)
runs once for each process and not once for each request.

Worker mode helps when the bootstrap is the main cost of a request, as in
most framework applications.  It does not make PHP code faster: on a script
that only prints a word, the only saving is the PHP engine's own request
startup and shutdown.  The price is isolation: state that the script keeps
survives from one request to the next (see "What Unit resets").

Tracker: https://github.com/freeunitorg/freeunit/issues/596

## Configuration

`"worker"` is a boolean.  It is valid on a PHP application without
`"targets"`:

```json
{
    "applications": {
        "app": {
            "type": "php",
            "root": "/www/app/public",
            "script": "worker.php",
            "worker": true
        }
    }
}
```

or on one target of a PHP application:

```json
{
    "applications": {
        "app": {
            "type": "php",
            "targets": {
                "main": {
                    "root": "/www/app/public",
                    "script": "worker.php",
                    "worker": true
                }
            }
        }
    }
}
```

Rules:

- `"worker": true` needs `"script"` in the same object.  A worker runs one
  fixed script; a target with only `"root"` has no script to keep running.
- An application can have one target with `"worker": true`.
- Other targets may sit next to the worker target.  The configuration
  loads, but every request for them gets a 500 response (see "Limits").
- `"worker"` at the application level is refused when the application has
  `"targets"`, as `"root"`, `"script"` and `"index"` are.  Set it on the
  target instead.
- `"worker": false` is the same as no `"worker"` member.
- The PHP module must be PHP 8.1 or later.
- Other application types do not know the option.

The control API refuses a configuration that breaks a rule:

| Case | `detail` | `location.path` |
| --- | --- | --- |
| no `"script"` | `The "worker" option requires the "script" option.` | `/applications/<app>/worker` or `/applications/<app>/targets/<target>/worker` |
| two worker targets | `The "targets" object must not have more than one target with the "worker" option.` | `/applications/<app>/targets/<target>/worker` |
| `"worker"` next to `"targets"` | `The "worker" option is mutually exclusive with the "targets" object.` | `/applications/<app>/worker` |
| not a boolean | `The "worker" value must be a boolean, but not a string.` | `/applications/<app>/worker` |
| PHP older than 8.1 | `The "worker" option requires PHP 8.1 or later, the module is PHP <version>.` | `/applications/<app>` |

The module checks the PHP version again when a process starts, because a
stored configuration can meet an older module after a downgrade.

Use `"processes"` and `"limits"` as for any application.  Set
`"limits": {"timeout": ...}` (see "Errors") and consider
`"limits": {"requests": ...}` to recycle processes (see "The life of a
process").

## A worker script

```php
<?php
// public/worker.php

require __DIR__ . '/../vendor/autoload.php';

$app = require __DIR__ . '/../bootstrap/app.php';  // once per process

$handler = static function () use ($app): void {
    // $_GET, $_POST, $_COOKIE, $_FILES and $_SERVER hold this request.
    $app->handle();                    // echo and header() answer it
};

while (unit_handle_request($handler)) {
    // The response is complete here.  Work for the request that is
    // done now can still read the superglobals.
    gc_collect_cycles();
}
```

The callable gets no arguments and its return value is ignored.  It reads
the request from the superglobals and `php://input`, and answers with
`echo`, `header()` and `http_response_code()`, as a classic script does.

## Other entry scripts

A worker application serves one script.  Give the other entry scripts of a
site, such as Drupal's `update.php`, `core/install.php` and
`core/rebuild.php`, a second application without `"worker"`, and choose the
application in the routes:

```json
{
    "routes": [
        {
            "match": {
                "uri": ["/update.php", "/update.php/*", "/core/install.php",
                        "/core/rebuild.php"]
            },
            "action": {"pass": "applications/direct"}
        },
        {
            "match": {"uri": ["*.php", "*.php/*", "!/index.php",
                              "!/index.php/*"]},
            "action": {"return": 404}
        },
        {
            "match": {"uri": ["!/index.php", "!/index.php/*"]},
            "action": {
                "share": "/www/site/web$uri",
                "fallback": {"pass": "applications/site"}
            }
        },
        {
            "action": {"pass": "applications/site"}
        }
    ],

    "applications": {
        "site": {
            "type": "php",
            "root": "/www/site",
            "script": "worker.php",
            "worker": true
        },

        "direct": {
            "type": "php",
            "root": "/www/site/web",
            "processes": {"max": 1, "spare": 0, "idle_timeout": 20}
        }
    }
}
```

The second rule matters: without it, `"share"` sends the source of every
other PHP file, `settings.php` with the database password included.  A real
site also refuses its other private files (`*.module`, `*.yml`, `/vendor/*`
and so on).

The two applications share the database and the session cookie, but not the
memory.  After `update.php`, a module installation or a cache rebuild that
another process ran, restart the worker application (see "The life of a
process"): its processes keep the old service container.

## Functions

All these functions exist only with PHP 8.1 or later; with an older PHP
`function_exists('unit_handle_request')` is false.

### `unit_handle_request(callable $handler): bool`

Waits for one request, runs `$handler` for it, completes the response and
returns `true`.  Each call serves exactly one request, so code after the
call (a framework's `terminate()`) runs once for each request.

It returns `false` when the process must stop: after a reconfiguration, at
shutdown, when the idle timer of `"processes"` ends the process, or on the
call after the request that reached `"limits": {"requests"}`.  Leave the
loop then and let the script end.  A later call logs the warning
`unit_handle_request() called again after it returned false, the script
ends` and ends the script as `exit()` does, so a script that ignores
`false` cannot spin for ever.

Other results:

- A `$handler` that is not callable: `TypeError` from the parameter check.
- Called in a process that does not run a worker target: `RuntimeException`
  with the message `unit_handle_request() called while not in worker mode`.
- Called while a request is open (from inside the handler, or from a
  shutdown function after `exit()` or a fatal error in a handler):
  `RuntimeException` with the message `unit_handle_request() called from a
  request handler`.
- Called from a shutdown function or a destructor after the script ended
  with no request open (after the loop, or after a fatal error when the
  request ended): `false`, and a later call ends the script as above.
  It serves no request then.

What happens when the handler fails is in "Errors".

### `unit_is_worker(): bool`

`true` in a process that runs a worker target: while the script boots,
inside a handler and between requests.  `false` in classic mode.

### `unit_finish_request(): bool`

The same function as `fastcgi_finish_request()`.  It flushes the output
buffers, sends the headers and completes the response; the handler keeps
running.  It returns `true`, or `false` when there is no request to finish
(the response is already complete, the script is booting, or it runs
between two requests).  It works in classic mode too.

### `unit_request_headers(): array`

The headers of the current request as `name => value`.  The router passes
header names to PHP in CGI form (`HTTP_ACCEPT_LANGUAGE`); the function
rebuilds them as PHP-FPM's `getallheaders()` does: `HTTP_` is dropped, `_`
becomes `-`, and each word starts with an upper case letter followed by
lower case ones (`HTTP_X_FORWARDED_FOR` gives `X-Forwarded-For`).  So the
spelling can differ from what the client sent.  It returns an empty array
when there is no request.  It works in classic mode too.

### `unit_response_headers(): array|bool`

The headers queued with `header()` so far, as `name => value`.  A name that
occurs twice keeps the last value.  It returns `false` when no request
context exists (for example in an `opcache.preload` script).  It works in
classic mode too.

### `unit_reset_statics(array $prefixes, array $keep = []): int`

Puts `static $x` variables back to the value in their declaration, and
returns the number of functions that it reset.  PHP code cannot do that
itself: reflection reads these variables but does not write them.  Classic
mode does it at the end of every request, so an application written for
classic mode may keep request data in them.

It resets all functions, except those whose lower-case names are keys of
`$keep`, and the methods of the classes whose names begin with one of
`$prefixes` (case does not matter; `""` selects all classes).  Static
properties, closures and property hooks are not touched; set static
properties with `ReflectionProperty::setValue()`.  Call it between two
requests:

```php
while (unit_handle_request($handler)) {
    unit_reset_statics(['App\\', 'Drupal\\']);
}
```

## What Unit resets between requests

Worker mode trades the full isolation of a classic request for speed.
Between two requests Unit resets only this:

- the output layer: output buffers that a handler left open are flushed
  into its response, and every request starts with the buffers of the
  `output_buffering`, `output_handler` and `implicit_flush` settings;
- the response headers and the status code;
- the superglobals `$_GET`, `$_POST`, `$_COOKIE`, `$_FILES`, `$_SERVER` and
  `$_REQUEST`, and `$_SESSION` is removed;
- the uploaded files, which are deleted at the end of each request;
- the request body and its `php://input` stream;
- the URL rewriter state of `output_add_rewrite_var()` and
  `session.use_trans_sid`;
- the request state of the `session` and `filter` extensions, and the
  `session.save_handler` setting, which `session_set_save_handler()` changes;
- `max_execution_time`, which `set_time_limit()` changes;
- the stat cache of `file_exists()`, `filemtime()` and similar functions.

Nothing else is reset.  This stays from one request to the next:

- static and global variables, class static properties and every object
  the script keeps;
- `ini_set()` changes.  Symfony's `Response::prepare()` empties
  `default_mimetype` for each 204 and 304 response, so a later response that
  sets no `Content-Type` gets none;
- the working directory (`chdir()`), `setlocale()`, `umask()`, `putenv()`,
  `date_default_timezone_set()`;
- `error_get_last()`, `libxml_get_errors()` with the
  `libxml_use_internal_errors()` setting, `http_get_last_response_headers()`
  and `memory_get_peak_usage()`;
- the string of `strtok()` and the seed of `mt_srand()`: after a fixed seed,
  `mt_rand()` can be predicted in every later request of the process;
- open files, streams, sockets and database connections;
- `$_ENV`;
- functions registered with `register_shutdown_function()`: they run when
  the script ends, not after each request.

So the application must not keep request data in any of them.  A value
that one client caused must not reach the next client through a static
cache, a singleton or a connection with session state.

The superglobals of a request are released at the start of the NEXT
`unit_handle_request()` call, not when the handler returns, so code between
two calls still sees the request it just served.  Destructors of objects
stored in a superglobal run then; their output reaches no client.

## The life of a process

1. The process starts and tells the router it is ready, then runs the
   script.  The router may send a request at once; it waits in the queue
   until the script calls `unit_handle_request()`.  So a slow bootstrap
   delays the first requests of each process.
2. The script boots.  Unit changes to the directory of the script once.
   `$_SERVER` already holds `SERVER_SOFTWARE`, `PHP_SELF`, `SCRIPT_NAME`,
   `SCRIPT_FILENAME` and `DOCUMENT_ROOT`; runners read them while they
   boot.  Output while the script boots (or between two requests) reaches
   no client: it is logged at info level as `PHP output: ...` and dropped.
   `header()` calls then are dropped too.
3. The script calls `unit_handle_request()` in a loop.
4. `unit_handle_request()` returns `false`, the loop ends, the script ends,
   shutdown functions and destructors run, and the process exits.

A process is recycled by `"limits": {"requests": N}`: the call that serves
the N-th request returns `true`, the next call returns `false`.  A script
can also leave the loop by its own counter; the router starts a new
process when it needs one.

A process can already hold other requests when its script ends, by a
`break`, `exit()` or a fatal error: the body of a big request comes after the
request itself.  Then the process takes no new request and runs the script
once more, from the start, for the requests it holds, and Unit logs `PHP
worker script ended with status <n>, it runs again for the requests that the
worker holds`.  It is a new PHP request: classes, static variables and
objects of the first run are gone, and changed files are read again.

The script is opened once for each process, so the OPcache check of
classic mode does not apply.  After a code change, restart the
application:

```
curl -X GET --unix-socket /path/to/control.unit.sock \
    http://localhost/control/applications/<name>/restart
```

OPcache can restart (after `opcache_reset()`, or when it is full and wastes
more than `opcache.max_wasted_percentage`) only when no PHP request uses it,
and a worker is one PHP request until its process ends.  So, with PHP 8.4 or
later, each worker leaves its loop after its next request when a restart is
waiting: `unit_handle_request()` returns `false` and a new process follows.
A worker that already has requests that wait for their bodies serves them first.
An idle worker still holds the cache until it gets a request.  Until the last
worker has left, new processes run without OPcache and serve one request each.

PHP 8.3 and older do not tell Unit about the restart.  There do not call
`opcache_reset()` in a worker, and give OPcache enough memory: after a reset
OPcache stores no new script, a process that starts runs without OPcache,
or, after `opcache.force_restart_timeout` (180 seconds), kills the other
processes of the application with SIGKILL, also in the middle of a request.
The restart of the application above gives it a new, empty OPcache.

OPcache compares the timestamps of files with the time of the PHP request,
and that is the start of the process.  With the default settings a worker
does not see a changed file that it includes again, and it does not cache a
file that is younger than the process.  Set
`opcache.file_update_protection=0`, and in development also
`opcache.revalidate_freq=0`.  A class or a function that is loaded cannot be
replaced in any case, by OPcache or by JIT: the process has to end.

Memory: Unit frees what the module allocates for a request.  Reference
cycles that the application creates are freed only by PHP's cycle
collector; call `gc_collect_cycles()` after each request (as in the
example) and use `"limits": {"requests"}` against slow leaks in libraries.

## Errors

- **Uncaught exception in the handler.**  PHP reports it as it reports an
  uncaught exception: it is logged, and the response has status 500 when
  `display_errors` is off and no header was sent yet.  With
  `display_errors` on, PHP prints the message with status 200, as in
  classic mode.  `unit_handle_request()` returns `true` and the script
  keeps running.  A handler set with `set_exception_handler()` is not
  called; catch `Throwable` in the handler instead.  The same holds for
  an exception thrown when the request ends (by an output buffer
  callback, a session save handler or a header callback) or when the
  next request starts (by such a callback that the code between two
  calls left), and for an exception whose `__toString()` throws: PHP
  names the second exception in a warning, and Unit reports it too.
  Only `exit()` ends the script.
- **`exit()` in the handler.**  The script ends: the response is completed,
  shutdown functions and destructors run, and the process exits with the
  `exit()` status.  Other requests that the process holds are served first,
  see "The life of a process".
- **Fatal error in the handler** (memory limit, `max_execution_time`, a
  function declared twice).  The script ends; shutdown functions run, so
  a framework's error page still reaches the client; the response has
  status 500 when `display_errors` is off and no header was sent; the
  process exits with status 255.  The router starts a new process when the
  application needs one.  A syntax error in an included file is not
  fatal: PHP throws `ParseError`, an uncaught exception unless the handler
  catches it.
- **Warnings of the request startup** ("Input variables exceeded", a
  body over `post_max_size`).  They go to the log as in classic mode and
  never to a handler set with `set_error_handler()`: Unit removes that
  handler while it starts a request and puts it back before the callable
  runs.  So a handler that throws `ErrorException`, as frameworks install
  one, cannot fail the startup, and a handler that prints cannot write
  into the response.
- **Request startup fails** (for example a request body that exceeds
  `memory_limit` while PHP parses it).  The client gets 503, Unit logs the
  alert `PHP worker request startup failed, the worker exits` and the
  process exits with status 1, as in classic mode.  Each such request
  costs a new process and a full bootstrap, so keep `post_max_size` well
  below `memory_limit`: PHP then refuses a body that is too big before
  it parses it.  Other requests that the process holds get 503 too.
- **The script ends without calling `unit_handle_request()`** (a classic
  script marked as a worker, or a bootstrap that fails or returns): Unit
  logs the alert `PHP worker script "<path>" ended without a call to
  unit_handle_request(), the worker exits` and the process exits with
  status 1 or with the script's own status.
- **The script ends by itself after it served requests:** Unit logs `PHP
  worker script ended with status <n>, the worker exits` (notice level
  for status 0, warning otherwise).  When it still holds requests, the
  script runs again first.

A script that fails while it boots is started again whenever a request
needs a process, and until
https://github.com/freeunitorg/freeunit/pull/919 is merged that happens at
fork speed while a request waits.  Without `"limits": {"timeout"}` such a
request waits for ever.  Set `"limits": {"timeout": ...}` for every worker
application.

## Timeouts

- `max_execution_time` applies to each request.  Unit arms the timer when
  a request starts; it covers the handler and the code that runs after
  `unit_handle_request()` returns, up to the next call.  The wait for a
  request is not timed.  The bootstrap is bounded by `max_execution_time`
  too.
- With a non-thread-safe PHP on Linux the timer counts CPU time of the
  process, so `sleep()` and waiting for I/O do not count.  With a
  thread-safe PHP on Linux it counts wall-clock time.
- `set_time_limit()` in the handler applies to the current request.  In the
  code outside of a request it changes the value for every later request.
- A timeout is a fatal error: the script and the process end (see
  "Errors").
- `"limits": {"timeout"}` is the router's limit.  When it runs out the
  client gets 503, but the handler keeps running; only
  `max_execution_time` ends it, and until then the process serves no other
  request.  Keep `max_execution_time` at or below `"limits": {"timeout"}`.

## Sessions, uploads, request body

- **Sessions.**  At the end of each request Unit writes and closes an open
  session, as `session_write_close()` does; `$_SESSION` is removed before
  the next request, which starts with a fresh session state.  A session
  save handler that a request registers with `session_set_save_handler()`
  is dropped at the end of that request, because it can hold objects of the
  request; register it in each request, before `session_start()` (Symfony
  and Drupal do).  A handler that the script registers outside of a request,
  as a rule while it boots, stays for all requests, also after one that
  used another handler.
  With `session.use_only_cookies=0`, `session_start()` defines the
  constant `SID` with the session id.  PHP cannot undefine a constant
  inside the long PHP request of a worker, so at the end of each request
  Unit sets `SID` to an empty string: a later request sees `SID` defined
  and empty until it starts a session, where in classic mode it is not
  defined.
- **Uploads.**  `$_FILES` is rebuilt for each request; the temporary files
  are deleted at its end, as in classic mode.  Move a file with
  `move_uploaded_file()` inside the handler.
- **Request body.**  `php://input` reads the body of the current request.
  Unit frees the body at the end of the request.  If the application
  keeps a `php://input` handle open past the request, the body (and its
  temporary file, for a body over 16 KiB) stays until the end of the
  first request after the handle is closed.  Read `php://input` only in
  the request that opened it.

## `unit_finish_request()` and work after the response

The router counts the process busy from the moment it takes a request
until the response is complete.  It counts the process idle while the
script boots and while it runs code between two `unit_handle_request()`
calls; a request that arrives then waits until the next call.

After `unit_finish_request()` the client has its response, and the
process is counted "detached" (busy, not idle) until the handler returns,
as with `fastcgi_finish_request()` in classic mode.  So the router does not
send a new request to a process that is still working for the previous
one.  Work done after `unit_handle_request()` returns is not counted that
way; keep it short or move it into the handler after
`unit_finish_request()`.

In one rare case (the router hands over a second request in the same read
as the first), the second request is served by the next
`unit_handle_request()` call; for it, `unit_finish_request()` completes the
response but the router counts the process idle until the handler returns.

## Limits

- One worker target for each application.  Requests for its other targets
  get a 500 response with an empty body, and Unit logs the alert `PHP
  target <n> is not served: the application runs a worker target` once
  for each process.  Such requests count for `"limits": {"requests"}`.
- PHP 8.1 or later.  Worker mode is tested with PHP 8.3 and later; 8.1 and
  8.2 are checked only at compile time.
- A client that closes the connection does not end the handler: Unit
  turns `ignore_user_abort` on in a worker, and the handler runs to its
  end with output disabled.  Unit sets it directly and not through the
  ini setting, so `ini_get('ignore_user_abort')` still shows the
  configured value, while `ignore_user_abort()` returns 1.  After
  `ignore_user_abort(false)`, for this and every later request of the
  process, a client that closes its connection while the handler writes
  makes PHP bail out of the script: shutdown functions run and the
  process exits.
- The functions have `unit_` names only; there are no `frankenphp_*`
  aliases.
- Framework adapters (runners for Symfony, Laravel Octane, Yii and others)
  are separate projects.
