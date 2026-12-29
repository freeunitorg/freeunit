#!/bin/sh
#
# Run unitd and serve requests from build/unit_app_test.  Both macOS
# workflows use this: .github/workflows/build-test-macos.yml and
# .circleci/config.yml.
#
# Usage: sh .github/scripts/macos-smoke.sh smoke|detached
# Run it from the source root after "gmake tests".
#
# smoke: unitd, the control API, and a real request.  The C suites call the
# library in this process and never start the daemon.  This does.  That is
# the path issue 595 came through, the router's half of the shared memory
# size check, which no C program exercises.  It also covers the shared
# memory of the port queue and the state store on 16 KiB pages.
#
# detached: the request is answered detached, the path
# nxt_unit_request_done_detached() and the FINISH retry handling of
# nxt_unit_run() take.  PHP's fastcgi_finish_request() and the ASGI
# background tasks use it.  unit_app_test -d fails the first two FINISH
# sends and nothing else, so libunit runs the retries and reports the
# finish on the third attempt; a finish that cannot be reported retires
# the worker after about 0.8 s, which the second request would then find.
# The application exits non-zero if the injected failures reach another
# edge, because then FINISH went out on its first attempt and this tested
# nothing.  That exit shows up here as a 502 for both requests, with the
# application's own line in the log.

set -eu

case "${1:-}" in
    smoke)    port=8391; app=smoke;    args='' ;;
    detached) port=8392; app=detached; args='"arguments":["-d"],' ;;
    *)
        echo "usage: $0 smoke|detached" >&2
        exit 2
        ;;
esac

smoke_dir="$PWD/.macos-$app"
rm -rf "$smoke_dir"
mkdir -p "$smoke_dir/state"

control_sock="$smoke_dir/control.unit.sock"
unitd_log="$smoke_dir/unit.log"

# A daemon that exits early fails the request below, and the log printed on
# failure says why.
./build/sbin/unitd --no-daemon \
    --statedir "$smoke_dir/state" \
    --pid "$smoke_dir/unit.pid" \
    --log "$unitd_log" \
    --control "unix:$control_sock" \
    --tmpdir "$smoke_dir" &
unitd_pid=$!

# On every exit: print the log when the script failed, then stop unitd, so
# that no path leaves it running.
cleanup() {
    rc=$?
    [ "$rc" -eq 0 ] || cat "$unitd_log" || true
    kill "$unitd_pid" 2> /dev/null || true
    wait "$unitd_pid" || true
}
trap cleanup EXIT

# The control API answering means unitd finished initializing and created
# the shared memory the router allocates on 16 KiB pages.
up=0
i=0
while [ "$i" -lt 100 ]; do
    if curl -sS -m 2 --unix-socket "$control_sock" \
             http://localhost/certificates > /dev/null 2>&1; then
        up=1
        break
    fi
    i=$((i + 1))
    sleep 0.2
done

if [ "$up" -eq 0 ]; then
    echo "the control API did not answer within 20 s"
    exit 1
fi

config=$(printf '{"listeners":{"127.0.0.1:%s":{"pass":"applications/%s"}},"applications":{"%s":{"type":"external","executable":"%s",%s"processes":1}}}' \
    "$port" "$app" "$app" "$PWD/build/unit_app_test" "$args")

printf '%s\n' "$config"
printf '%s\n' "$config" > "$smoke_dir/config.json"

# --fail-with-body: a 4xx or 5xx from the control API fails here, with the
# error body, instead of 20 s later with no listener.
curl -sS -m 10 --fail-with-body --unix-socket "$control_sock" \
     -X PUT -d @"$smoke_dir/config.json" http://localhost/config
echo

request() {
    printf 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n' \
    | nc -w 5 127.0.0.1 "$port" || true
}

check_alive() {
    if ! kill -0 "$unitd_pid" 2> /dev/null; then
        echo "unitd died while the request was served"
        exit 1
    fi
}

smoke() {
    why="the listener did not answer"
    answer=0
    last=""
    i=0
    while [ "$i" -lt 100 ]; do
        last=$(request)

        case "$last" in
            *"Hello world!"*)
                answer=1
                break
                ;;
            *" 500 "*)
                why="the request got 500"
                ;;
        esac

        i=$((i + 1))
        sleep 0.2
    done

    printf '%s\n' "$last"

    if [ "$answer" -ne 1 ]; then
        echo "$why"
        exit 1
    fi

    check_alive

    # "failed to start" also matches "failed to start a process".
    case "$(cat "$unitd_log")" in
        *"failed to start"* | *"failed to apply new conf"*)
            echo "unitd logged a start failure"
            exit 1
            ;;
    esac
}

detached() {
    first=$(request)

    case "$first" in
        *"Hello world!"*) ;;
        *)
            printf '%s\n' "$first"
            echo "the detached request did not answer"
            exit 1
            ;;
    esac

    # The retries give up after about 0.8 s.  Wait past that and ask again:
    # a worker retired by a finish it could not report is gone.
    sleep 2

    second=$(request)

    case "$second" in
        *"Hello world!"*) ;;
        *)
            printf '%s\n' "$second"
            echo "the worker did not survive the detached finish"
            exit 1
            ;;
    esac

    check_alive

    # A give-up logs one of these and retires the worker.  The second request
    # above fails then too; this line names the reason.
    case "$(cat "$unitd_log")" in
        *"failed to report a detached"* | *"failed to report detached"*)
            echo "the detached finish was not reported"
            exit 1
            ;;
    esac

    # The second request makes the helper check the first one's FINISH
    # failures, and the shutdown makes it check the second one's.  On a miss
    # it logs this and exits, and unitd may serve the request from a fresh
    # process, so the log is the signal.
    case "$(cat "$unitd_log")" in
        *"the injected failures did not reach the detached finish"*)
            echo "the injected failures missed the detached finish"
            exit 1
            ;;
    esac

    # And the verdict itself, required rather than optional: a run that never
    # armed the injection reports nothing, and both requests above pass, so
    # without this the test is green on the empty test.
    case "$(cat "$unitd_log")" in
        *"unit_app_test: "*" injected failures, all spent on FINISH"*)
            ;;
        *)
            echo "the application did not report on its injection"
            exit 1
            ;;
    esac
}

"$app"
