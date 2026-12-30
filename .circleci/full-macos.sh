#!/bin/sh

# The steps of the full-macos job of .circleci/config.yml.  Run it from the
# top of the checkout: full-macos.sh php|build|test.
#
# "test" runs the suite in shards side by side.  Each shard has its own copy
# of the built tree, because tests write into the tree, and its own --port.

set -eu

PHP_PREFIX="$HOME/php-embed"
WORK=/tmp/shards
JUNIT=/tmp/junit
SHARDS=4
JOBS="$(sysctl -n hw.ncpu)"

build_php() {
    if [ -x "$PHP_PREFIX/bin/php-config" ]; then
        echo "PHP from the cache"
        return 0
    fi

    cd /tmp
    curl -fsSLO "https://www.php.net/distributions/php-$PHP_VERSION.tar.xz"
    echo "$PHP_SHA256  php-$PHP_VERSION.tar.xz" | shasum -a 256 -c -
    tar -xJf "php-$PHP_VERSION.tar.xz"
    cd "php-$PHP_VERSION"
    ./configure --prefix="$PHP_PREFIX" --disable-all --enable-embed=shared \
        --enable-session --enable-filter --enable-tokenizer --enable-ctype \
        --enable-posix --enable-pcntl --enable-mbstring --disable-mbregex
    make -j"$JOBS"
    make install
}

# $1: extra flags of the top configure.
configure_unit() {
    cc_opt=""
    ld_opt=""
    for name in openssl@3 pcre2 zlib zstd brotli; do
        dir="$(brew --prefix "$name")"
        cc_opt="$cc_opt -I$dir/include"
        ld_opt="$ld_opt -L$dir/lib -Wl,-rpath,$dir/lib"
    done
    ./configure --openssl --zlib --zstd --brotli "$@" \
        --cc-opt="$cc_opt" --ld-opt="$ld_opt"
}

build_python() {
    py="$(brew --prefix python@3.14)"
    ./configure python --config="$py/bin/python3.14-config" \
        --lib-path="$py/Frameworks/Python.framework/Versions/3.14/lib"
    gmake -j"$JOBS" python3.14
}

build() {
    src="$PWD"
    mkdir -p "$WORK"
    # A copy for the --otel build, taken before anything is configured.
    cp -R "$src" "$WORK/otel"

    configure_unit
    gmake -j"$JOBS"
    build_python
    ./configure php --module=php --config="$PHP_PREFIX/bin/php-config" \
        --lib-path="$PHP_PREFIX/lib"
    gmake -j"$JOBS" php

    cd "$WORK/otel"
    configure_unit --otel
    gmake -j"$JOBS"
    build_python
    cd "$src"

    for name in fake_upstream fake_otlp; do
        cargo build --release --manifest-path "test/$name/Cargo.toml"
        sudo mkdir -p /usr/local/bin
        sudo cp "test/$name/target/release/$name" /usr/local/bin/
    done

    "$(brew --prefix python@3.14)/bin/python3.14" -m venv /tmp/venv
    /tmp/venv/bin/pip install -q -r test/requirements.txt

    i=1
    while [ "$i" -le "$SHARDS" ]; do
        cp -R "$src" "$WORK/s$i"
        i=$((i + 1))
    done
}

# $1: tree, $2: name, $3: base port, then the test files.
# As on Linux, the suite runs as root.  As root, macOS aborts the child of
# unitd which loads the Python module, unless the Objective-C fork safety
# check is off.  The limit of open files is too low by default, too.
run_pytest() {
    tree="$1"
    name="$2"
    port="$3"
    shift 3

    cd "$tree"
    # shellcheck disable=SC2016
    sudo sh -c 'ulimit -n 10240
        exec env TMPDIR=/tmp OBJC_DISABLE_INITIALIZE_FORK_SAFETY=YES \
            /tmp/venv/bin/pytest -o addopts= -q -rfE --print-log "$@"' \
        sh --port "$port" --junitxml="$JUNIT/$name.xml" "$@"
}

# The unitctl tests of unitctl.yml, then a few commands against a running
# unitd.
run_unitctl() {
    (cd tools/unitctl && gmake test && cargo build --bin unitctl)

    dir=/tmp/unitctl-smoke
    mkdir -p "$dir/state"
    ./build/sbin/unitd --no-daemon --statedir "$dir/state" \
        --pid "$dir/unit.pid" --log "$dir/unit.log" \
        --control "unix:$dir/control.sock" --tmpdir "$dir" &
    unitd_pid=$!
    trap 'cat "$dir/unit.log"; kill $unitd_pid; wait $unitd_pid || true' EXIT

    ctl() {
        tools/unitctl/target/debug/unitctl -s "unix:$dir/control.sock" -w 5 "$@"
    }

    ctl status
    echo '{"listeners":{"127.0.0.1:8393":{"pass":"routes"}},"routes":[{"action":{"return":204}}]}' > "$dir/config.json"
    ctl execute -m PUT -p /config -f "$dir/config.json"
    ctl listeners | grep 8393
    tools/unitctl/target/debug/unitctl instances
}

# What a killed process of unitd left behind: the head of one unit.log, and
# the newest crash report of macOS, which names the reason of an abort().
show_crash() {
    echo "==================== head of one unit.log"
    sudo sh -c 'for f in /tmp/unit-test-*/unit.log; do head -n 30 "$f"; break; done' || true

    sleep 15
    echo "==================== newest crash report"
    sudo sh -c 'ls -t /Library/Logs/DiagnosticReports/*.ips \
        /var/root/Library/Logs/DiagnosticReports/*.ips \
        /Users/*/Library/Logs/DiagnosticReports/*.ips 2>/dev/null \
        | head -n 1 | while read -r f; do echo "$f"; head -c 6000 "$f"; done' || true
}

# What failed, on a few lines.  Uses the variables of run_tests.
report() {
    for name in $names; do
        echo "==================== $name"
        grep -E '^(FAILED|ERROR) |^test .*(ok|FAILED)$|^test result' \
            "$JUNIT/$name.log" | cut -c 1-200
        tail -n 8 "$JUNIT/$name.log" | cut -c 1-300
    done

    if [ "$status" -ne 0 ]; then
        echo "==================== alerts left in the unit.log files"
        sudo sh -c 'grep "\[alert\]" /tmp/unit-test-*/unit.log' | head -n 60 || true
        show_crash
        echo "failed:$failed"
    fi
}

run_tests() {
    mkdir -p "$JUNIT"
    chmod o+x "$HOME"

    pids=""
    names=""

    # test_otel.py needs the --otel tree.
    i=1
    while [ "$i" -le "$SHARDS" ]; do
        files="$(cd "$WORK/s$i" && printf '%s\n' test/test_*.py | grep -v '/test_otel\.py$' \
            | awk -v n="$SHARDS" -v i="$i" 'NR % n == i % n')"
        # shellcheck disable=SC2086
        run_pytest "$WORK/s$i" "pytest-$i" "$((17080 + i * 1000))" $files \
            > "$JUNIT/pytest-$i.log" 2>&1 &
        pids="$pids $!"
        names="$names pytest-$i"
        i=$((i + 1))
    done

    run_pytest "$WORK/otel" otel 22080 test/test_otel.py \
        > "$JUNIT/otel.log" 2>&1 &
    pids="$pids $!"
    names="$names otel"

    # The unit tests of the OpenTelemetry crate itself.
    (cd "$WORK/otel/src/otel" && cargo test) > "$JUNIT/otel-rust.log" 2>&1 &
    pids="$pids $!"
    names="$names otel-rust"

    (run_unitctl) > "$JUNIT/unitctl.log" 2>&1 &
    pids="$pids $!"
    names="$names unitctl"

    start="$(date +%s)"
    status=0
    failed=""
    # shellcheck disable=SC2086
    set -- $names
    for pid in $pids; do
        if wait "$pid"; then
            echo "$1: passed after $(($(date +%s) - start)) s or less"
        else
            echo "$1: FAILED"
            status=1
            failed="$failed $1"
        fi
        shift
    done

    # The short result, also kept as an artifact.
    report | tee "$JUNIT/report.txt"

    return "$status"
}

case "${1:-}" in
    php) build_php ;;
    build) build ;;
    test) run_tests ;;
    *) echo "usage: $0 php|build|test" >&2; exit 2 ;;
esac
