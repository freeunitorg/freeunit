#!/bin/sh
# Build FreeUnit with the Python module on Alpine and run the tests that
# depend on timing or on the word size, once normally and once on one CPU.
#
# The 1.37.1 regressions (a WebSocket close frame lost when an exception
# followed it, and the 32-bit shm limits) passed the x86 CI and failed on
# Alpine builders: on one CPU, on 32-bit, or under load.  This runs the same
# tests in that shape.  Run inside an Alpine container, from the source tree:
#
#   docker run --rm --platform linux/arm/v7 -v "$PWD:/src" -w /src \
#       alpine:3.24 sh .github/scripts/alpine-timing.sh
#
# MODE=c builds and runs the C tests only (for emulated architectures, where
# the pytest process checks cannot see the process titles).
#
# It also builds one PHP module for each PHP version that Alpine packages
# and checks that unitd loads all of them.  Every Alpine libphp has the file
# name "libphp.so".  musl loads a DT_NEEDED name only once, so in one process
# a second PHP module bound to the libphp of the first one and did not load.

set -eu

MODE=${MODE:-pytest}
FILES=${FILES:-test/test_asgi_websockets.py test/test_python_shm_limit.py}

apk add --no-cache build-base linux-headers openssl-dev pcre2-dev \
    python3-dev py3-pytest py3-openssl procps-ng util-linux-misc > /dev/null

echo "arch: $(uname -m), userland: $(apk --print-arch), cpus: $(nproc)"

PHP_VERSIONS=

if [ "$MODE" = pytest ]; then
    apk add --no-cache php84-dev php84-embed php85-dev php85-embed > /dev/null
    PHP_VERSIONS="84 85"

    # PHP 8.6 is in edge/testing only.  Without it, 8.4 and 8.5 are checked.
    if apk add --no-cache \
        --repository https://dl-cdn.alpinelinux.org/alpine/edge/testing \
        php86-dev php86-embed > /dev/null
    then
        PHP_VERSIONS="$PHP_VERSIONS 86"
    else
        echo "::warning::php86 is not available from edge/testing," \
             "PHP 8.6 is not checked"
    fi
fi

./configure --openssl --tests
make -j"$(nproc)"

if [ "$MODE" = c ]; then
    make -j"$(nproc)" tests
    ./build/tests
    exit 0
fi

./configure python --config=python3-config
make -j"$(nproc)"

for v in $PHP_VERSIONS; do
    ./configure php --module="php$v" --config="php-config$v" \
        --lib-path="/usr/lib/php$v"
    make -j"$(nproc)" "php$v"
done

# Start unitd and read the log: one "module: php" line per PHP module, and
# no alert.  The main process starts the controller after discovery.
dir=$(mktemp -d)
./build/sbin/unitd --no-daemon --modulesdir build/lib/unit/modules \
    --statedir "$dir" --pid "$dir/unit.pid" --log "$dir/unit.log" \
    --control "unix:$dir/control.sock" --tmpdir "$dir" &
unitd=$!

i=0
while ! grep -qs "controller started" "$dir/unit.log" && [ $i -lt 30 ]; do
    sleep 1
    i=$((i + 1))
done

kill "$unitd"
wait "$unitd" || true

rc=0

for v in $PHP_VERSIONS; do
    if ! grep "module: php " "$dir/unit.log" | grep -q "/php$v.unit.so"; then
        echo "php$v.unit.so is not loaded"
        rc=1
    fi
done

if grep "\[alert\]" "$dir/unit.log"; then
    rc=1
fi

if [ $rc -ne 0 ]; then
    cat "$dir/unit.log"
    exit $rc
fi

echo "PHP modules loaded: $PHP_VERSIONS"
rm -rf "$dir"

# A lost close frame leaves a test blocked in recv() until the harness
# guard fires (--test-timeout, 300 s by default).  The slowest test here
# takes about 5 s on armv7, so 60 s still fails a hang quickly in both
# runs below.
TIMEOUT=${TIMEOUT:-60}

# shellcheck disable=SC2086
python3 -m pytest -p no:cacheprovider --durations=10 \
    --test-timeout "$TIMEOUT" $FILES || rc=1

# One CPU: the router and the application share it, which is how the
# close-frame and queue tests failed on the builders.
# shellcheck disable=SC2086
taskset -c 0 python3 -m pytest -p no:cacheprovider --durations=10 \
    --test-timeout "$TIMEOUT" test/test_asgi_websockets.py || rc=1

exit $rc
