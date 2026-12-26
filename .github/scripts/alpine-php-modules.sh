#!/bin/sh
# Build one PHP module for each PHP version that Alpine edge packages and
# check that unitd loads all of them.  Run inside an alpine:edge container,
# from the source tree:
#
#   docker run --rm -v "$PWD:/src" -w /src alpine:edge \
#       sh .github/scripts/alpine-php-modules.sh
#
# Every Alpine libphp has the file name "libphp.so".  musl loads a
# DT_NEEDED name only once, so when discovery loaded all modules in one
# process, a second PHP module bound to the libphp of the first one and did
# not load.
#
# It needs edge: PHP 8.6 is in edge/testing, and it links the libxml2 of
# edge (libxml2.so.16).  The stable releases have the libxml2 that PHP 8.4
# and 8.5 link (libxml2.so.2), and one system cannot have both.

set -eu

# PHP_VERSIONS must install.  A version in PHP_OPTIONAL that does not
# install gives a warning and is not checked: edge can have a package that
# is not yet rebuilt for the libxml2 of edge on one architecture.
PHP_VERSIONS=${PHP_VERSIONS:-84 85 86}
PHP_OPTIONAL=${PHP_OPTIONAL:-}

TESTING=https://dl-cdn.alpinelinux.org/alpine/edge/testing

apk add --no-cache build-base linux-headers pcre2-dev python3 > /dev/null

checked=
for v in $PHP_VERSIONS; do
    if apk add --no-cache --repository "$TESTING" \
        "php$v-dev" "php$v-embed" > /dev/null
    then
        checked="$checked $v"
    elif echo " $PHP_OPTIONAL " | grep -q " $v "; then
        echo "::warning::php$v does not install on $(apk --print-arch)," \
             "PHP $v is not checked"
    else
        echo "php$v does not install"
        exit 1
    fi
done

PHP_VERSIONS=${checked# }

echo "arch: $(uname -m), userland: $(apk --print-arch)," \
     "release: $(cat /etc/alpine-release), cpus: $(nproc)"

./configure
make -j"$(nproc)"

for v in $PHP_VERSIONS; do
    ./configure php --module="php$v" --config="php-config$v" \
        --lib-path="/usr/lib/php$v"
    make -j"$(nproc)" "php$v"
done

# Start unitd and ask the main process which PHP modules it registered:
# one per PHP version, and no alert in the log.  The "module:" lines of the
# log come from the discovery children, so they do not show what main kept.
# /status needs the router, which main starts after discovery.
dir=$(mktemp -d)
./build/sbin/unitd --no-daemon --modulesdir build/lib/unit/modules \
    --statedir "$dir" --pid "$dir/unit.pid" --log "$dir/unit.log" \
    --control "unix:$dir/control.sock" --tmpdir "$dir" &
unitd=$!

i=0
while ! grep -qs "router started" "$dir/unit.log" && [ $i -lt 30 ]; do
    sleep 1
    i=$((i + 1))
done

# The PHP versions in /status/modules/php, one "major.minor" per line.
versions=$(python3 - "$dir/control.sock" <<'PY'
import json
import socket
import sys

sock = socket.socket(socket.AF_UNIX)
sock.connect(sys.argv[1])
sock.sendall(b'GET /status/modules/php HTTP/1.0\r\nHost: localhost\r\n\r\n')

data = b''
while chunk := sock.recv(65536):
    data += chunk

modules = json.loads(data.split(b'\r\n\r\n', 1)[1])
if isinstance(modules, dict):
    modules = [modules]

for module in modules:
    print('.'.join(module['version'].split('.')[:2]))
PY
) || versions=

# unitd can have exited already: then kill fails, and set -e must not
# stop the script before the check and the log below.
kill "$unitd" 2> /dev/null || true
wait "$unitd" || true

rc=0

for v in $PHP_VERSIONS; do
    want=$(echo "$v" | sed 's/^\(.\)/\1./')
    if ! echo "$versions" | grep -qx "$want"; then
        echo "php$v.unit.so is not registered by the main process" \
            "(registered: $(echo "$versions" | xargs))"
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
