#!/bin/sh

# $1: "compare" (chosen tests as root on 1.37.3 and on the candidate) or
# "user" (the whole suite on the candidate, not as root).

set -eu

MODE="$1"
REPO=https://github.com/freeunitorg/freeunit.git
CAND=e53beb2f67f45f0314ef4e3f2619dfec71bd596b
BASE=refs/tags/1.37.3
PHP_VERSION=8.5.14
PHP_SHA256=1aa2b57cb65747377cb76c54c21780b6fb5b1906af431f8e2812e5ab3435e17e

W=/tmp/w
OUT=/tmp/out
PHP_PREFIX="$HOME/php-embed"
JOBS="$(sysctl -n hw.ncpu)"

mkdir -p "$W" "$OUT"

say() { echo "=== $*"; }

build_php() {
    cd /tmp
    curl -fsSLO "https://www.php.net/distributions/php-$PHP_VERSION.tar.xz"
    echo "$PHP_SHA256  php-$PHP_VERSION.tar.xz" | shasum -a 256 -c -
    tar -xJf "php-$PHP_VERSION.tar.xz"
    cd "php-$PHP_VERSION"
    PKG_CONFIG_PATH="$(brew --prefix zlib)/lib/pkgconfig" \
    ./configure --prefix="$PHP_PREFIX" --disable-all --enable-embed=shared \
        --enable-session --enable-filter --enable-tokenizer --enable-ctype \
        --enable-posix --enable-pcntl \
        --with-zlib --enable-mbstring --disable-mbregex
    make -j"$JOBS"
    make install
}

flags() {
    cc_opt=""
    ld_opt=""
    for name in openssl@3 pcre2 zlib zstd brotli; do
        dir="$(brew --prefix "$name")"
        cc_opt="$cc_opt -I$dir/include"
        ld_opt="$ld_opt -L$dir/lib -Wl,-rpath,$dir/lib"
    done
}

# $1: tree.  "&&" chains: set -e is off inside a function called with "||".
build_tree() (
    cd "$1" && flags \
        && ./configure --openssl --zlib --zstd --brotli \
            --cc-opt="$cc_opt" --ld-opt="$ld_opt" \
        && gmake -j"$JOBS" \
        && gmake -j"$JOBS" tests \
        && py="$(brew --prefix python@3.14)" \
        && ./configure python --config="$py/bin/python3.14-config" \
            --lib-path="$py/Frameworks/Python.framework/Versions/3.14/lib" \
        && gmake -j"$JOBS" python3.14 \
        && ./configure php --module=php --config="$PHP_PREFIX/bin/php-config" \
            --lib-path="$PHP_PREFIX/lib" \
        && gmake -j"$JOBS" php
)

say packages
pkgs="make openssl@3 pcre2 python@3.14 pkgconf zlib zstd brotli"
# shellcheck disable=SC2086
brew install $pkgs > "$OUT/brew.log" 2>&1 \
    || { brew update --quiet && brew install $pkgs >> "$OUT/brew.log" 2>&1; }

say fetch
git init -q "$W/cand"
cd "$W/cand"
git fetch -q --depth 1 "$REPO" "$CAND"
git checkout -q "$CAND"
git init -q "$W/base"
cd "$W/base"
git fetch -q --depth 1 "$REPO" "$BASE"
git checkout -q FETCH_HEAD
# The same tests for both servers.
rm -rf "$W/base/test"
cp -R "$W/cand/test" "$W/base/test"

say php
(build_php) > "$OUT/php.log" 2>&1 || { tail -n 40 "$OUT/php.log"; exit 1; }

say "build the candidate"
build_tree "$W/cand" > "$OUT/build-cand.log" 2>&1 \
    || { tail -n 40 "$OUT/build-cand.log"; exit 1; }

cargo build --release --manifest-path "$W/cand/test/fake_upstream/Cargo.toml" \
    > "$OUT/fake.log" 2>&1
sudo mkdir -p /usr/local/bin
sudo cp "$W/cand/test/fake_upstream/target/release/fake_upstream" /usr/local/bin/
"$(brew --prefix python@3.14)/bin/python3.14" -m venv /tmp/venv
/tmp/venv/bin/pip install -q -r "$W/cand/test/requirements.txt"
chmod o+x "$HOME"

# $1: "sudo" or empty, $2: tree, $3: base port, then test files or ids.
pt() {
    as="$1"
    tree="$2"
    port="$3"
    shift 3
    cd "$tree"
    # shellcheck disable=SC2016,SC2086
    $as sh -c 'ulimit -n 10240
        exec env TMPDIR=/tmp OBJC_DISABLE_INITIALIZE_FORK_SAFETY=YES \
            /tmp/venv/bin/pytest -o addopts= -v -rfEs --print-log "$@"' \
        sh --port "$port" "$@"
}

if [ "$MODE" = user ]; then
    say "full pytest on the candidate as $(id -un)"
    files="$(cd "$W/cand" && ls test/test_*.py | grep -v '/test_otel\.py$')"
    # shellcheck disable=SC2086
    pt "" "$W/cand" 17080 $files > "$OUT/user.log" 2>&1 || true
    grep -E ' (FAILED|ERROR)|^(FAILED|ERROR) ' "$OUT/user.log" | head -n 150 || true
    tail -n 5 "$OUT/user.log"
    exit 0
fi

say "build 1.37.3"
build_tree "$W/base" > "$OUT/build-base.log" 2>&1 \
    || { tail -n 40 "$OUT/build-base.log"; exit 1; }

open="test/test_tls_sni.py::test_tls_sni_empty_san
test/test_php_compression.py::test_php_compression_identity_refused_already_coded
test/test_python_application.py::test_python_application_encoding
test/test_python_isolation_chroot.py
test/test_control_socket_peer.py
test/test_asgi_websockets.py::test_asgi_websockets_frame_over_buffer_limit"
gone=test/test_python_requeue_last_worker.py::test_python_requeue_last_worker_client_gone

for t in cand base; do
    say "$t: open failures"
    # shellcheck disable=SC2086
    pt sudo "$W/$t" 18080 $open 2>&1 | tail -n 250 || true
    for i in 1 2 3 4 5 6; do
        say "$t: client_gone, run $i"
        pt sudo "$W/$t" 19080 "$gone" > "$OUT/gone.log" 2>&1 || true
        grep -E 'request started|round|claimed|parked|passed|failed' "$OUT/gone.log" | tail -n 8 || true
    done
    say "$t: websocket frame limit, 30 runs"
    ok=0
    bad=0
    i=0
    while [ "$i" -lt 30 ]; do
        i=$((i + 1))
        if pt sudo "$W/$t" 20080 \
            test/test_asgi_websockets.py::test_asgi_websockets_frame_over_buffer_limit \
            > "$OUT/ws.log" 2>&1
        then
            ok=$((ok + 1))
        else
            bad=$((bad + 1))
            grep -E '^E |passed|failed' "$OUT/ws.log" | tail -n 12 || true
        fi
    done
    say "$t: websocket passed $ok, failed $bad"
done
