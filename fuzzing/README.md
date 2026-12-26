# Fuzzing unit

These tests are generally advised to run only on GNU/Linux.

## Build fuzzers using libFuzzer.

Running `sh fuzzing/build-fuzz.sh` can build all the fuzzers with standard
`ASan` and `UBSan`.

### More comprehensive How-to Guide.

#### Export flags that are to be used by Unit for fuzzing.

Note that in `CFLAGS` and `CXXFLAGS`, any type of sanitizers can be added.

- [AddressSanitizer](https://clang.llvm.org/docs/AddressSanitizer.html),
    [ThreadSanitizer](https://clang.llvm.org/docs/ThreadSanitizer.html),
    [MemorySanitizer](https://clang.llvm.org/docs/MemorySanitizer.html),
    [UndefinedBehaviorSanitizer](https://clang.llvm.org/docs/UndefinedBehaviorSanitizer.html),
    [LeakSanitizer](https://clang.llvm.org/docs/LeakSanitizer.html).

```shell
$ export CC=clang
$ export CXX=clang++
$ export CFLAGS="-g -DFUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION -fsanitize=fuzzer-no-link"
$ export CXXFLAGS="-g -DFUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION  -fsanitize=fuzzer-no-link"
$ export LIB_FUZZING_ENGINE="-fsanitize=fuzzer"
```

#### Build Unit for Fuzzing.

```shell
$ ./configure --no-regex --no-pcre2 --fuzz=$LIB_FUZZING_ENGINE
$ make fuzz -j$(nproc)
```

#### Running fuzzers.

```shell
$ mkdir -p build/fuzz_basic_seed
$ mkdir -p build/fuzz_http_chunk_seed
$ mkdir -p build/fuzz_http_controller_seed
$ mkdir -p build/fuzz_http_h1p_seed
$ mkdir -p build/fuzz_http_h1p_peer_seed
$ mkdir -p build/fuzz_http_h1p_peer_response_seed
$ mkdir -p build/fuzz_http_parse_seed
$ mkdir -p build/fuzz_http_ws_utf8_seed
$ mkdir -p build/fuzz_json_seed
$ mkdir -p build/fuzz_router_app_response_seed
$ mkdir -p build/fuzz_unit_msg_seed

$ ./build/fuzz_basic            build/fuzz_basic_seed            fuzzing/fuzz_basic_seed_corpus
$ ./build/fuzz_http_chunk       build/fuzz_http_chunk_seed       fuzzing/fuzz_http_chunk_seed_corpus
$ ./build/fuzz_http_controller  build/fuzz_http_controller_seed  fuzzing/fuzz_http_seed_corpus
$ ./build/fuzz_http_h1p         build/fuzz_http_h1p_seed         fuzzing/fuzz_http_seed_corpus
$ ./build/fuzz_http_h1p_peer    build/fuzz_http_h1p_peer_seed    fuzzing/fuzz_http_seed_corpus
$ ./build/fuzz_http_h1p_peer_response \
                                build/fuzz_http_h1p_peer_response_seed \
                                fuzzing/fuzz_http_h1p_peer_response_seed_corpus
$ ./build/fuzz_http_parse       build/fuzz_http_parse_seed       fuzzing/fuzz_http_parse_seed_corpus
$ ./build/fuzz_http_ws_utf8     build/fuzz_http_ws_utf8_seed     fuzzing/fuzz_http_ws_utf8_seed_corpus
$ ./build/fuzz_json             build/fuzz_json_seed             fuzzing/fuzz_json_seed_corpus
$ ./build/fuzz_router_app_response build/fuzz_router_app_response_seed fuzzing/fuzz_router_app_response_seed_corpus
$ ./build/fuzz_unit_msg         build/fuzz_unit_msg_seed         fuzzing/fuzz_unit_msg_seed_corpus
```

### Differential targets.

Four targets check a result, not only that the code does not crash.  Each
one aborts on a difference, so a wrong answer is reported like a crash.

- `fuzz_http_chunk` decodes a chunked body two times: one time as a single
  buffer, and one time cut into pieces given to the decoder in chains of one
  to three buffers.  The two runs must give the same verdict, the same end
  of the message, and the same decoded bytes.  The first input byte seeds
  the cuts.
- `fuzz_http_h1p_peer_response` parses an upstream response header in the
  same way as the proxy: it continues after each read that returned
  `NXT_AGAIN`.  A run that gets the header a few bytes at a time must give
  the same status, header size and fields as a run that gets it in one pass.
  The first input byte seeds the read sizes.
- `fuzz_http_parse` runs the HTTP/1 request parser alone, without the router
  and without `nxt_h1proto.c`.  It parses each request in one pass, and a few
  bytes at a time with the unread bytes moved to a new buffer when one is
  full, as the router does.  Both runs must agree.  The result, the method,
  the version, the path and the fields must match a second, simpler
  implementation in the target, so a good request that the parser refuses, or
  refuses with another error, is a finding too.  Byte 0 holds the parser
  flags, byte 1 seeds the read sizes.  If the parser gets a second copy, add
  it to `nxt_http_parsers[]`: all copies must give the same result.
- `fuzz_http_ws_utf8` runs the UTF-8 check for WebSocket text messages and
  close reasons on masked frames that are split into several buffers.  It
  compares the verdict after each frame with a small validator written from
  Unicode Table 3-7.  Byte 0 selects a close reason, byte 1 seeds the cuts,
  bytes 2-5 are the masking key.

Here is more information about [LibFuzzer](https://llvm.org/docs/LibFuzzer.html).

## Build fuzzers using other fuzzing engines.

- [Honggfuzz](https://github.com/google/honggfuzz/blob/master/docs/PersistentFuzzing.md).
- [AFLplusplus](https://github.com/AFLplusplus/AFLplusplus/blob/stable/utils/aflpp_driver/README.md).


## Requirements.

You will likely need at least the following packages installed (package names
may vary).

```
clang, llvm & compiler-rt
```

`fuzz_unit_msg` (`nxt_unit_msg_fuzz.c`) is linked against libunit rather than
the core library: it feeds one router-to-application port message through
`nxt_unit_process_msg()` and the request handler.  Its input format and what
the harness steers are described at the top of the file.

`fuzz_router_app_response` (`nxt_router_app_response_fuzz.c`) is the other
side of that trust boundary: the router decoding an `nxt_unit_response_t` an
application handed back, through `nxt_router_response_header_parse()` in
`src/nxt_router.c` (extracted from `nxt_router_response_ready_handler()` so
it can be driven without a port message or a live application).  The fuzz
input *is* the response buffer, byte for byte -- no framing on top.

## In CI

`.github/workflows/fuzzing.yml` builds these targets with clang, ASan and
UBSan and runs `fuzzing/run-ci.sh`, which gives each target a bounded
libFuzzer budget against its seed corpus and fails on the first crash.

```shell
$ fuzzing/run-ci.sh                                   # all eleven, 60s each
$ fuzzing/run-ci.sh -t 120 fuzz_http_h1p              # one target, longer
```

A pull request that touches `src/nxt_http*`, `src/nxt_h1proto*`,
`src/nxt_controller*`, `src/nxt_conf*`, `src/nxt_unit*`, `src/nxt_router*` or
`fuzzing/` runs all eleven targets -- roughly eleven minutes; a manual
`workflow_dispatch` takes a budget and a target list as inputs.  Reproducers
land in `build/fuzz-artifacts/` and are uploaded as an artifact when the job
fails.

Each target finishes within a second or two of its budget.  `run-ci.sh` caps
it at the budget plus a minute anyway -- libFuzzer only checks the budget
between runs -- and treats hitting that cap as a warning rather than a
failure, while distinguishing it from a kill that arrives early: an OOM is a
finding, not slowness.

It sets `UBSAN_OPTIONS=halt_on_error=1`.  `-fsanitize=undefined` is
recoverable by default -- UBSan prints the report and carries on, libFuzzer
exits 0, and the check goes green on a finding.  It deliberately does *not*
set `print_stacktrace=1`, which reintroduces the symbolizer cost below; the
report keeps its file:line and the reproducer is saved, so rerun the
reproducer with `UBSAN_OPTIONS=print_stacktrace=1` when you want the trace.

It also passes `-print_funcs=0`, which is worth knowing about if you run the
fuzzers by hand.  libFuzzer symbolizes every newly covered function to print
its `NEW_FUNC` line, and llvm-symbolizer needs about thirteen seconds per call
against a 14 MB ASan+UBSan binary.  On a fresh corpus -- which is what CI has
every time -- that is the whole run: `fuzz_json` managed **7 executions in 90
seconds** with the default, and **1,190,884 in 31 seconds** without it.  Crash
reports keep their symbols either way; those come from the sanitizer's stack
printer, not from libFuzzer's coverage output.

This is a smoke gate, not a campaign.  It replaced an OSS-Fuzz CIFuzz job
that could not have worked here: the OSS-Fuzz `unit` project is marked
`disabled: true` ("Project is archived") and its `main_repo` is
`https://github.com/nginx/unit`, so a run from this repository would have
built upstream's source rather than the pull request's.
