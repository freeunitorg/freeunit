#!/bin/sh
#
# Phase 0 of docs/php-async-trueasync.md: build the FreeUnit PHP module against
# a PHP TrueAsync tree (php-src + ext/async) and run the PHP tests in serial
# mode (coroutines are NOT driven yet).  This proves the build and that nothing
# regresses before any async code is written.  It changes nothing in the stock
# build: it only produces a separate PHP under $PREFIX and a module linked to
# it.
#
# Usage:
#   tools/php-async/build-trueasync.sh deps     # apt-get the build deps (root)
#   tools/php-async/build-trueasync.sh clone    # fetch php-src + ext/async
#   tools/php-async/build-trueasync.sh php       # buildconf+configure+make+install PHP
#   tools/php-async/build-trueasync.sh module    # build the FreeUnit php module
#   tools/php-async/build-trueasync.sh test      # run the PHP tests against it
#   tools/php-async/build-trueasync.sh all       # every stage in order
#
# Environment:
#   WORKDIR         build tree (default /home/user/php-async-build)
#   PHP_SRC_BRANCH  php-src branch (default true-async-fpm)
#   EXT_BRANCH      php-async branch (default true-async-fpm)
#   JOBS            make -j (default: nproc)
#
# Requirements: PHP 8.6+ sources come from the branch; libuv >= 1.49 is
# recommended (1.45 minimum; 1.45-1.48 has an io_uring crash under load).

set -eu

WORKDIR="${WORKDIR:-/home/user/php-async-build}"
PHP_SRC_BRANCH="${PHP_SRC_BRANCH:-true-async-fpm}"
EXT_BRANCH="${EXT_BRANCH:-true-async-fpm}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"

PHP_SRC="$WORKDIR/php-src"
PREFIX="$WORKDIR/prefix"
PHP_CONFIG="$PREFIX/bin/php-config"

# Repo root = two levels up from this script.
unset CDPATH
FREEUNIT="$(cd -- "$(dirname -- "$0")/../.." && pwd)"

log() { printf '\n=== %s ===\n' "$*"; }

stage_deps() {
    log "deps (needs root)"
    apt-get update
    apt-get install -y pkg-config build-essential autoconf bison re2c \
        libxml2-dev libsqlite3-dev libuv1-dev
    printf 'libuv: '; pkg-config --modversion libuv || true
}

stage_clone() {
    log "clone php-src ($PHP_SRC_BRANCH) + ext/async ($EXT_BRANCH)"
    mkdir -p "$WORKDIR"
    if [ ! -d "$PHP_SRC/.git" ]; then
        git clone --depth 1 --branch "$PHP_SRC_BRANCH" \
            https://github.com/true-async/php-src "$PHP_SRC"
    fi
    if [ ! -d "$PHP_SRC/ext/async/.git" ]; then
        rm -rf "$PHP_SRC/ext/async"
        git clone --depth 1 --branch "$EXT_BRANCH" \
            https://github.com/true-async/php-async "$PHP_SRC/ext/async"
    fi
    git -C "$PHP_SRC" log -1 --format='php-src %h %s'
    git -C "$PHP_SRC/ext/async" log -1 --format='ext/async %h %s'
}

stage_php() {
    log "build PHP (embed SAPI + async) into $PREFIX"
    cd "$PHP_SRC"
    ./buildconf --force
    # --enable-embed: FreeUnit links libphp.  --enable-async: load ext/async.
    # --enable-async-request-switch: the per-request state switch hook.
    ./configure \
        --prefix="$PREFIX" \
        --enable-embed=shared \
        --enable-async \
        --enable-async-request-switch \
        --disable-cgi \
        --without-pear
    make -j"$JOBS"
    make install
    "$PHP_CONFIG" --version
    "$PHP_CONFIG" --php-sapis
    "$PREFIX/bin/php" -v
    "$PREFIX/bin/php" -m | grep -i async || echo "WARNING: async module not reported"
}

stage_module() {
    log "build FreeUnit php module against $PHP_CONFIG"
    cd "$FREEUNIT"
    ./configure --tests
    # --lib-path: php-config --ldflags does not carry the path to libphp.so,
    # so the configure link test and the module need it explicitly.  It also
    # sets an rpath so the module finds libphp.so at run time.
    ./configure php --module=php --config="$PHP_CONFIG" --lib-path="$PREFIX/lib"
    make php
    ls -l build/lib/unit/modules/php.unit.so
}

stage_test() {
    log "run PHP tests (serial mode)"
    cd "$FREEUNIT/test"
    # libphp.so lives under the PHP prefix; make the loader find it.
    LD_LIBRARY_PATH="$PREFIX/lib:${LD_LIBRARY_PATH:-}" \
        pytest test_php_application.py test_php_server_variables.py \
        -p no:cacheprovider -q
}

case "${1:-all}" in
    deps)   stage_deps ;;
    clone)  stage_clone ;;
    php)    stage_php ;;
    module) stage_module ;;
    test)   stage_test ;;
    all)    stage_clone; stage_php; stage_module; stage_test ;;
    *) echo "unknown stage: $1" >&2; exit 2 ;;
esac
