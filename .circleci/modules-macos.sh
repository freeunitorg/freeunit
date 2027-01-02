#!/bin/sh

# The build_* functions are called by name.
# shellcheck disable=SC2329

# Every language module on macOS.  Each one is built on its own, so one
# failure does not hide the others, then its application tests run as a normal
# user and as root.  OBJC_DISABLE_INITIALIZE_FORK_SAFETY is left unset on
# purpose: a module which unitd cannot load as root must show up here.
# Run it from the top of the checkout.
#
# /tmp/modules/report.txt has the result of every run on a few lines.  It is
# an artifact of the job: read that file instead of the output of the step.

set -u

PHP_PREFIX="$HOME/php-embed"
OUT=/tmp/modules
JOBS="$(sysctl -n hw.ncpu)"
MODULES="python php perl ruby java nodejs go wasm wasm-wasi-component"

mkdir -p "$OUT"

cc_opt=""
ld_opt=""
for name in openssl@3 pcre2; do
    dir="$(brew --prefix "$name")"
    cc_opt="$cc_opt -I$dir/include"
    ld_opt="$ld_opt -L$dir/lib -Wl,-rpath,$dir/lib"
done

JAVA_HOME="$(brew --prefix openjdk@21)/libexec/openjdk.jdk/Contents/Home"
PATH="$JAVA_HOME/bin:$PATH"
export JAVA_HOME PATH

build_python() {
    py="$(brew --prefix python@3.14)"
    ./configure python --config="$py/bin/python3.14-config" \
        --lib-path="$py/Frameworks/Python.framework/Versions/3.14/lib" &&
        gmake -j"$JOBS" python3.14
}

build_php() {
    ./configure php --module=php --config="$PHP_PREFIX/bin/php-config" \
        --lib-path="$PHP_PREFIX/lib" && gmake -j"$JOBS" php
}

build_perl() {
    ./configure perl --perl="$(brew --prefix perl)/bin/perl" &&
        gmake -j"$JOBS" perl
}

build_ruby() {
    "$(brew --prefix ruby)/bin/gem" install --no-document rack &&
        ./configure ruby --ruby="$(brew --prefix ruby)/bin/ruby" \
            --module=ruby && gmake -j"$JOBS" ruby
}

build_java() {
    ./configure java --home="$JAVA_HOME" && gmake -j"$JOBS" java
}

build_nodejs() {
    ./configure nodejs && gmake node-local-install DESTDIR=node
}

build_go() {
    ./configure go --go-path= && gmake go && gmake go-install
}

build_wasm() {
    # shellcheck disable=SC2016
    gmake -C pkg/contrib .wasmtime \
        WASMTIME_URL='https://github.com/bytecodealliance/wasmtime/releases/download/v$(WASMTIME_VERSION)/wasmtime-v$(WASMTIME_VERSION)-src.tar.gz' &&
        ./configure wasm --rpath \
            --include-path="$PWD/pkg/contrib/wasmtime/artifacts/include" \
            --lib-path="$PWD/pkg/contrib/wasmtime/artifacts/lib" &&
        gmake -j"$JOBS" wasm
}

build_wasm_wasi_component() {
    ./configure wasm-wasi-component &&
        CARGO_INCREMENTAL=0 gmake wasm-wasi-component
}

# The tests of the wasm module compile their guests at test time, with a clang
# which knows the wasm target (Apple's does not) and the sources in
# pkg/contrib.
WASM_PATH="$(brew --prefix llvm)/bin:$(brew --prefix lld)/bin"

wasm_guests() {
    PATH="$WASM_PATH:$PATH" gmake -C pkg/contrib .wasi-sysroot libunit-wasm
}

tests_of() {
    case "$1" in
        nodejs) echo test/test_node_application.py ;;
        wasm) echo test/test_wasm.py ;;
        wasm-wasi-component) echo test/test_wasm-wasi-component.py ;;
        *) echo "test/test_${1}_application.py" ;;
    esac
}

# $1: module, $2: "user" or "root".
run_tests() {
    log="$OUT/$1-$2.log"
    sudo=""
    # A band of ports for each user: what root leaves in TIME_WAIT must not
    # be in the way of the next run as a normal user.
    port=8080
    if [ "$2" = root ]; then
        sudo="sudo"
        port=9080
    fi

    path="$PATH"
    [ "$1" = wasm ] && path="$WASM_PATH:$PATH"

    # A hung run is killed, so that the other modules still get theirs.
    (sleep 240 && echo "TIMEOUT after 240 s" >> "$log" &&
        sudo pkill -9 -f /tmp/venv/bin/pytest && sudo pkill -9 unitd) &
    watchdog=$!

    # shellcheck disable=SC2016,SC2086
    $sudo sh -c 'ulimit -n 10240
        exec env PATH="$1" JAVA_HOME="$2" HOME="$HOME" TMPDIR=/tmp \
            PYTHONDONTWRITEBYTECODE=1 \
            /tmp/venv/bin/pytest -o addopts= -q -rfEs --print-log \
            --port "$4" "$3"' \
        sh "$path" "$JAVA_HOME" "$(tests_of "$1")" "$port" > "$log" 2>&1
    status=$?
    pkill -P "$watchdog" sleep
    # Skipping every test is not a pass.
    if [ "$status" -eq 0 ] && ! tail -n 1 "$log" | grep -q '[0-9] passed'; then
        status=1
    fi

    echo "$1 as $2: exit $status: $(tail -n 1 "$log" | cut -c 1-150)" \
        | tee -a "$OUT/report"
    grep -E '^(FAILED|ERROR|SKIPPED)|exited on signal|failed to (load|open)|dlopen' \
        "$log" | cut -c 1-250 | sort | uniq -c | head -n 15 | tee -a "$OUT/report"
    grep -E '\[alert\]|\[error\]|TIMEOUT' "$log" | cut -c 21-300 |
        sed 's/[0-9]\{2,\}#[0-9]*/N/' | sort | uniq -c | sort -rn | head -n 8 | tee -a "$OUT/report"

    # What the next user must be able to remove.
    sudo rm -rf /tmp/unit-test-*
}

if ! { ./configure --openssl --cc-opt="$cc_opt" --ld-opt="$ld_opt" &&
    gmake -j"$JOBS"; } > "$OUT/core.log" 2>&1; then
    tail -n 30 "$OUT/core.log"
    exit 1
fi

"$(brew --prefix python@3.14)/bin/python3.14" -m venv /tmp/venv
/tmp/venv/bin/pip install -q -r test/requirements.txt || exit 1
chmod o+x "$HOME"

built=""
failed=0
for module in $MODULES; do
    fn="build_$(echo "$module" | tr '-' '_')"
    echo "==================== build $module"
    if "$fn" > "$OUT/build-$module.log" 2>&1; then
        built="$built $module"
        echo "$module: built" | tee -a "$OUT/report"
    else
        failed=1
        echo "$module: BUILD FAILED" | tee -a "$OUT/report"
        tail -n 25 "$OUT/build-$module.log" | cut -c 1-300 \
            | tee -a "$OUT/report"
    fi
done

case " $built " in
    *" wasm "*)
        if ! wasm_guests > "$OUT/wasm-guests.log" 2>&1; then
            failed=1
            echo "wasm: GUESTS NOT BUILT" | tee -a "$OUT/report"
            tail -n 15 "$OUT/wasm-guests.log" | cut -c 1-300 \
                | tee -a "$OUT/report"
        fi
        ;;
esac

# Java last: it is the one which has hung.
# shellcheck disable=SC2086
order="$(printf '%s\n' $built | grep -v '^java$')"
echo " $built " | grep -q ' java ' && order="$order java"
for module in $order; do
    for who in user root; do
        echo "==================== $module as $who"
        run_tests "$module" "$who"
        [ "$status" -eq 0 ] || failed=1
    done
done

echo "==================== report"
cat "$OUT/report"

exit "$failed"
