# FreeUnit threat model

FreeUnit is a web application server. It is the maintained continuation of
NGINX Unit. One daemon, `unitd`, accepts HTTP and TLS connections, serves
static files, proxies requests, and runs applications in PHP, Python, Perl,
Ruby, Java, Go, Node.js and WebAssembly. A JSON control API changes the
configuration at run time. The configuration can also come from a file
(`--config`), and the control API can be off (`--control none`).

## Processes

- The **main** process runs as root. It starts all other processes. It
  starts the controller and the router again when one of them exits.
- The **controller** serves the control API and stores the configuration.
- The **router** owns every client connection: HTTP/1.1, TLS, WebSocket,
  routing, static files and the proxy. It has several threads.
- The **discovery** process finds the language modules at start and exits.
  It loads each module file in a child process of its own.
- Each **application** has a prototype process and worker processes. They
  run with the user, the group and the isolation settings of the
  configuration. The language module and `libunit` (`src/nxt_unit.c`) run
  in these processes. With `rootfs`, the prototype makes its mounts in a
  mount namespace of its own. If the host refuses that namespace and the
  configuration does not ask for it, the mounts are made in the namespace
  of the main process, and the log has a warning.
- The controller, the router and the discovery process run as the
  unprivileged user of `--user`.

## Where untrusted input enters

1. **Clients of a listener.** Not trusted. All bytes of a connection: the
   TLS handshake, the request line, header fields, the body, chunked
   framing, WebSocket frames, and the timing of reads, writes and closes.
2. **Upstream servers of a `proxy` action.** The administrator chooses the
   address, but the response bytes are not trusted. A hostile upstream may
   break its own responses. It must not corrupt the router or reach the
   data of other requests.
3. **Application processes.** The administrator chooses the code, but the
   router does not trust the process. A defect in application code often
   lets a client run its own code in the application process. Such a
   process must not crash or control the router, read the requests of
   another application, or leave its user, namespaces, root file system or
   cgroup.
4. **Local users.** A user who cannot open the control socket is not
   trusted. This covers the control socket and its permissions, the state
   directory, the pid file, log files, temporary files, and the tools in
   `tools/` (`unitc`, `setup-unit`, `unitctl`), which an administrator
   often runs as root.
5. **The file system below a `share`.** The files belong to the
   administrator. The path comes from the client, so the options `chroot`,
   `follow_symlinks` and `traverse_mounts` must hold for every request
   target.

The **configuration is trusted.** By default only root can open the control
socket. Whoever writes the configuration can run code as the configured
users. That is the design, not a defect. See
https://docs.freeunit.org/howto/security/#secure-socket-and-state.

Three options of `unitd` change this boundary:

- `--config FILE` loads the configuration from a file, which is trusted
  too. The state directory is then neither read nor written. The control
  API answers only `GET` requests, so no peer of the control socket can
  change the configuration. A file that is not valid stops `unitd`.
- `--control none` opens no control socket at all.
- `--control unix:@name` uses an abstract socket (Linux only). It has no
  file and no file permissions. Every process of the network namespace can
  connect to it, so the check of the peer credentials is the only access
  control. The check accepts root, the user that `unitd` runs as, and the
  user and the group of `--control-user` and `--control-group`.

## How the router and an application talk

This boundary has the most code of our own, and an application process
controls one side of it.

- The router writes each request as a `nxt_unit_request_t` record
  (`src/nxt_unit_request.h`) into a chunk of shared memory. The application
  process reads it through `libunit`.
- The application writes its response as a `nxt_unit_response_t` record
  (`src/nxt_unit_response.h`) and body buffers into shared memory. The
  router decodes them in `nxt_router_response_header_parse()` and
  `nxt_router_response_ready_handler()` (`src/nxt_router.c`). The record
  can carry the first body bytes itself (`piggyback_content`).
- A string in these records is a relative offset (`nxt_unit_sptr_t`). The
  length of a field name is one byte, so a name has at most 255 bytes
  (`src/nxt_unit_field.h`).
- Parts of a request body and WebSocket frames (`src/nxt_unit_websocket.h`)
  cross the same boundary. WebSocket frames go in both directions.
- A shared memory segment has 640 chunks of 16 KiB and a header with the
  chunk map (`src/nxt_port_memory_int.h`). Both sides map the segment for
  reading and writing. When the segments have no free chunk, the writer
  makes a new segment. An application process that is at its `shm` limit
  waits until the router releases a chunk (the `OOSM` and `SHM_ACK`
  messages).
- A body part of at most 1024 bytes can travel inside a message, with no
  chunk.
- A message of at most 31 bytes goes through a ring buffer in shared
  memory (`src/nxt_app_queue.h`, `src/nxt_port_queue.h`, `src/nxt_nncq.h`,
  `src/nxt_app_nncq.h`). A longer message, or one that carries a file
  descriptor, goes through a Unix socket pair as `nxt_port_msg_t`
  (`src/nxt_port.h`, `src/nxt_port_socket.c`), and a marker of one byte in
  the ring buffer keeps its place in the order. So the messages of one
  request use both channels.

Treat every record, every message and every field of shared memory that an
application process can write as hostile input to the router. The process
can also change shared memory while the router reads it. So the router
must read a length, an offset, a chunk map or a queue index once, check
it, and use that copy. A loop over a queue that an application process can
corrupt must have a bound.

## Properties that must hold

Name the property that a defect breaks. It makes the report easier to
judge.

1. **Own response only, in order.** The response header reaches the client
   once, and before any body byte. Body parts and WebSocket frames follow
   in order, also when the messages of a request use both the ring buffer
   and the socket. No part reaches another request or another connection.
2. **Process death.** An application process can die at any moment: a
   crash, a kill signal or a timeout. After that the router must not use
   freed memory or a closed descriptor. A router thread that still serves a
   request of the dead process can hold its port. The queue and the
   descriptor of that port stay valid until the last holder releases it.
3. **Conservation.** When a request ends, in any way, its shared memory
   chunks, buffers, descriptors and timers are released.
4. **Progress.** Every accepted request ends with a response, an error
   status or a closed connection. A client or an upstream must not, through
   the code of FreeUnit, make a router thread or all workers of an
   application wait without end. An application process can always stop
   its own application. It must not make a router thread or another
   application wait.
5. **Connection life.** A closed connection or a finished request gets no
   more reads, writes or timer handlers.
6. **Request isolation.** The module code of FreeUnit keeps no data of one
   request for the next request in the same worker process.
7. **Field widths.** A length, a count or an index that does not fit its
   protocol field is refused with an error. It is never cut. An offset or
   a length that a peer supplies is checked against the buffer that holds
   it.

A model of this boundary and of properties 1 to 6 is at
https://github.com/andypost/freeunit-model. Of property 7 it has some
cases only, for example a field name of more than 255 bytes.

## Components that matter most

- Request parsing and the protocol state: `src/nxt_http_parse.c`,
  `src/nxt_h1proto*.c`, `src/nxt_http_request.c`, `src/nxt_http_chunk_parse.c`,
  `src/nxt_websocket*.c`, `src/nxt_http_websocket.c`.
- Routing and actions: `src/nxt_http_route*.c`, `src/nxt_http_static.c`,
  `src/nxt_http_proxy.c`, `src/nxt_upstream*.c`, `src/nxt_http_rewrite.c`,
  `src/nxt_http_return.c`, variables and templates (`src/nxt_var.c`,
  `src/nxt_tstr.c`, `src/nxt_js.c`, `src/nxt_http_js.c`), response
  compression (`src/nxt_http_compression.c`), the access log
  (`src/nxt_router_access_log.c`).
- A route decides access. A request that passes a `match` condition which
  should refuse it, or that makes `share` serve a file outside its
  directory, is a security defect.
- TLS: `src/nxt_openssl.c`, certificate storage (`src/nxt_cert.c`).
- The boundary between the router and an application, as described above:
  `src/nxt_router.c`, `src/nxt_port*.c`, `src/nxt_unit.c`.
- Isolation and credentials: `src/nxt_isolation.c`, `src/nxt_clone.c`,
  `src/nxt_cgroup.c`, `src/nxt_credential.c`, `src/nxt_capability.c`,
  `src/nxt_process.c`.
- The language modules: `src/nxt_php_sapi.c`, `src/python/`, `src/perl/`,
  `src/ruby/`, `src/java/` (C and Java), `src/nodejs/`, `go/`,
  `src/wasm/`, `src/wasm-wasi-component/` (Rust). Look at how each one
  turns request data into the values of its language, and at the paths it
  builds from the request target.
- The controller: `src/nxt_controller.c`, `src/nxt_conf*.c`. Parsing and
  validation of the configuration matter less, because the input is
  trusted. Peer checks on the control socket matter.
- OpenTelemetry, a build option (`--otel`): `src/nxt_otel.c` and
  `src/otel/` (Rust). It reads trace headers of the client.
- `tools/` and the entry point script of the images in `pkg/docker/`.

Less important or out of scope:

- `test/`, `src/test/`, `fuzzing/` and every block under `#if (NXT_TESTS)`
  are test code. `unitd` and the modules do not contain these blocks.
- Sources that `pkg/contrib` downloads (njs, Wasmtime and others), OpenSSL
  and the language runtimes are third-party code. A defect there goes to
  its own project. It is in scope here only when FreeUnit calls that code
  in a wrong way.
- `docs/` and the packaging recipes under `pkg/` other than `pkg/docker/`.

## How to exercise it

The image has three builds of the same commit.

- `/src` is a build as users run it, with debug symbols and no `--debug`.
  It has every language module that built. List them with
  `ls /src/build/lib/unit/modules/`.
- `/src-asan` is a `--debug` build of the core with AddressSanitizer and
  UBSan, with the Python and PHP modules. Its log has debug lines. Use it
  to confirm a memory error.
- `/src-fuzz/build/fuzz_*` are the ten libFuzzer targets of `fuzzing/`,
  built with AddressSanitizer and UBSan.

The image has no WebAssembly module and no OpenTelemetry support. Say in
the report that a finding there comes from reading the code only.

Start a daemon with its own directories and load a configuration:

```
mkdir -p /tmp/u/state /tmp/u/tmp
chmod 1777 /tmp/u/tmp
/src/build/sbin/unitd --no-daemon --log /tmp/u/unit.log \
    --control unix:/tmp/u/control.sock --pid /tmp/u/unit.pid \
    --statedir /tmp/u/state --tmpdir /tmp/u/tmp \
    --modulesdir /src/build/lib/unit/modules &
curl --unix-socket /tmp/u/control.sock -X PUT \
    -d '{"listeners": {"127.0.0.1:8080": {"pass": "routes"}},
         "routes": [{"action": {"share": "/src/test/$uri"}}]}' \
    http://localhost/config
curl -i http://127.0.0.1:8080/pytest.ini
```

The router runs as an unprivileged user. It keeps a large request body in
a file of `--tmpdir`, so that directory must be writable for it.

The same with a configuration file and no control API. It needs no state
directory. Stop the first daemon before you start this one:

```
cat > /tmp/u/config.json <<'EOF'
{"listeners": {"127.0.0.1:8080": {"pass": "routes"}},
 "routes": [{"action": {"share": "/src/test/$uri"}}]}
EOF
/src/build/sbin/unitd --no-daemon --log /tmp/u/unit.log \
    --config /tmp/u/config.json --control none --pid none \
    --tmpdir /tmp/u/tmp --modulesdir /src/build/lib/unit/modules &
```

For the sanitizer build use `/src-asan/build/sbin/unitd` and
`/src-asan/build/lib/unit/modules`. A report of a sanitizer is in the file
of `--log`.

The tests:

- `cd /src && pytest --print-log test/test_static.py` runs one file of the
  test suite as root. `test/unit/applications/` shows how a test configures
  an application of each language. Small applications are in `test/python/`,
  `test/php/`, `test/java/` and the directories beside them.
- `/src/build/tests` and `/src-asan/build/tests` run the C tests. The
  programs `unit_msg_test`, `unit_port_recv_test` and `unit_close_test` in
  the same directories test `libunit`.
- `cd /src-fuzz && sh fuzzing/run-ci.sh -t 60 fuzz_http_h1p` runs one fuzz
  target for 60 seconds with its seed corpus and its dictionary. With no
  target name it runs all ten. The script shows which corpus and which
  dictionary belong to each target.
- Three targets take the bytes of a peer that is not a client.
  `fuzz_router_app_response` is the router that decodes the response of an
  application. `fuzz_unit_msg` is `libunit` that receives a message of the
  router. `fuzz_http_h1p_peer_response` is the proxy that reads the
  response header of an upstream.

The tests are the best offline examples of the configuration.

## How we rate severity

We score with CVSS 3.1, as `SECURITY.md` says. State the attacker from the
list above and the configuration that the defect needs. A defect in the
default form of a documented feature counts more than one that needs an
unusual configuration. Our published advisories show how we rated earlier
defects: https://github.com/freeunitorg/freeunit/security/advisories.

- **Critical:** a client or an upstream gets code execution in the router
  or in the main process.
- **High:**
  - Memory corruption in the router, the controller or the main process
    that a client or an upstream controls, also with no exploit shown.
  - A crash or an endless stall of the router that any client can cause in
    a common configuration. It drops or blocks every connection of the
    server.
  - Memory corruption or code execution in an application process,
    through `libunit` or the module code of FreeUnit, that a client or an
    upstream controls.
  - A client reads router memory, or the data of another request or
    connection (properties 1 and 6).
  - Request smuggling, or injection of a request line, a header field or a
    body toward an upstream or an application.
  - A client reads files that the server must not serve in the default
    form of a feature, for example the source or the private files of an
    application.
  - A compromised application process crashes or controls the router,
    reads the data of another application, or leaves its isolation.
  - A local user without access to the control socket gains privileges or
    changes the configuration.
- **Medium:**
  - A route rule or a `share` restriction is passed, and the effect needs
    a certain configuration or stays inside one application.
  - A client adds or changes records of the access log.
  - A client crashes or blocks one application through the module code of
    FreeUnit, with no memory corruption. The other applications keep
    running.
  - A client passes a configured limit of `settings.http`, or makes the
    server lose memory, descriptors or shared memory chunks with each
    request (property 3).
- **Low:**
  - A defect that only the administrator can reach through the control
    API or the configuration.
  - A leak of a small, fixed amount of memory, or a wrong value in a log.

A denial of service that stays inside the configured limits is not a
vulnerability. Slow clients and many connections are examples.

## Not a vulnerability

- A dangerous configuration: a `share` of a sensitive directory, an
  application that runs as root, JavaScript in a template, a proxy to any
  address, or isolation that is turned off.
- A control socket that the administrator opened on a TCP address, or to
  other users with `--control-mode`, `--control-user` or `--control-group`.
- The behaviour of application code. What a PHP script or a servlet does
  with a request is a matter of the application, not of FreeUnit.
- A defect that only a `--debug` build has, and what such a build writes
  to its log. Release builds are made without `--debug`. `/src-asan` is a
  debug build: confirm a finding from it in `/src`, or say that you could
  not.
- A sanitizer report that comes only from a test program, from a fuzz
  harness itself, or from a missing free at process exit. A leak that a
  client can repeat without limit is a finding.
- A missing hardening flag in this image. The image is built for analysis.
  Release builds use `./configure --hardening=default`.

## One finding, one cause

Report each root cause once, and name every way to reach it in the same
report. If a defect is also in the tag of the newest release, say so: we
then fix the release branch too. Only the latest minor line gets security
fixes, as `SECURITY.md` says. You do not need to check older lines.
