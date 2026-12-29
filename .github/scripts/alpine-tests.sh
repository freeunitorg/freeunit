#!/bin/sh
# Build FreeUnit with every language module on Alpine (musl, busybox) and run
# the whole pytest suite, split into shards.  alpine-tests.yml runs this in a
# privileged container, from the source tree:
#
#   alpine-tests.sh deps          install the packages
#   alpine-tests.sh build         build unitd, the modules and the helpers
#   alpine-tests.sh test K N      run shard K (from 1) of N
#
# The runtimes are the ones that Alpine packages, as a distribution build has
# them, not the ones that the Ubuntu legs of build-test.yml install.

set -eu

# The one PHP and Java version of the Alpine release.
PHP=${PHP:-85}
JAVA_HOME=${JAVA_HOME:-/usr/lib/jvm/java-25-openjdk}
export JAVA_HOME
# cargo-component, which Alpine does not package, is built into .ci-bin.
CARGO_COMPONENT=${CARGO_COMPONENT:-0.21.1}
export PATH="$PWD/.ci-bin:$PATH"

deps() {
    apk add --no-cache \
        build-base linux-headers openssl-dev pcre2-dev zlib-dev zstd-dev \
        brotli-dev njs-dev \
        python3-dev py3-pytest py3-openssl py3-brotli py3-zstandard \
        perl-dev ruby-dev "php$PHP" "php$PHP-dev" "php$PHP-embed" "php$PHP-session" \
        go nodejs npm openjdk25-jdk \
        wasmtime-dev clang clang-dev lld wasi-compiler-rt \
        cargo rust rust-wasm \
        bash curl findmnt git musl-locales openssl pkgconf procps-ng setpriv \
        strace tzdata \
        util-linux-misc xz \
        > /dev/null

    gem install rack --no-document
}

build() {
    if ! .ci-bin/cargo-component --version; then
        cargo install "cargo-component@$CARGO_COMPONENT" --locked \
            --root /tmp/cargo-component
        mkdir -p .ci-bin
        cp /tmp/cargo-component/bin/cargo-component .ci-bin/
    fi

    ./configure --tests --openssl --njs --zlib --zstd --brotli --otel \
        --cc-opt="$(pkg-config --cflags njs)"
    make -j"$(nproc)"
    make -j"$(nproc)" build/unit_app_test build/unit_websocket_echo

    ./configure perl
    ./configure php --module=php --config="php-config$PHP" \
        --lib-path="/usr/lib/php$PHP"
    ./configure python --config=python3-config
    ./configure ruby --module=ruby
    ./configure java --home="$JAVA_HOME"
    ./configure go --go-path=
    ./configure nodejs
    ./configure wasm --include-path=/usr/include --lib-path=/usr/lib
    ./configure wasm-wasi-component

    make -j"$(nproc)" perl php python3 ruby java go wasm
    BINDGEN_EXTRA_CLANG_ARGS="$(pkg-config --cflags njs)" \
        make wasm-wasi-component
    make go-install

    npm install -g node-gyp
    # npm 12 runs no install script of a package that is not allowed, and
    # the one of unit-http compiles the addon.
    npm_config_dangerously_allow_all_scripts=true \
        make node-local-install DESTDIR=node
    test -f node/node_modules/unit-http/build/Release/unit-http.node

    # On this temporary branch only: the Rust unit tests of the otel crate,
    # on musl.
    cargo test --release --locked --manifest-path src/otel/Cargo.toml

    # The guest fixtures of the wasm tests are compiled at test time.
    make -C pkg/contrib .wasi-sysroot libunit-wasm

    for helper in fake_upstream fake_otlp; do
        cargo build --release --manifest-path "test/$helper/Cargo.toml"
        cp "test/$helper/target/release/$helper" "build/$helper"
    done

    # Not needed to run the tests, and most of the size of the artifact.  The
    # Rust target directories stay for the cache; the workflow does not pack
    # them.
    rm -f build/lib/libotel.a build/lib/libnxt.a
}

# Seconds that a test file takes, for every file over about 10 s.  In
# descending order: each goes to the shard with the least load.  The other
# files are round-robin.  A missing entry costs only balance, not coverage.
# The "Run shard" step prints the durations to recompute this list from.
HEAVY="
    test/test_settings.py:100
    test/test_php_detached_max.py:97
    test/test_java_application.py:87
    test/test_conftest_recovery.py:78
    test/test_python_idle_reap.py:68
    test/test_java_websockets.py:64
    test/test_proxy_timeout_race.py:61
    test/test_app_lifecycle.py:59
    test/test_python_compression.py:50
    test/test_app_start_timeout.py:49
    test/test_python_stuck_request.py:49
    test/test_asgi_websockets.py:48
    test/test_otel.py:47
    test/test_procman.py:36
    test/test_python_application.py:36
    test/test_asgi_websockets_unsent.py:33
    test/test_asgi_application.py:32
    test/test_node_websockets.py:32
    test/test_python_isolation.py:31
    test/test_go_isolation.py:30
    test/test_port_truncated.py:27
    test/test_proxy.py:24
"

# Shard 1 also runs the tests that restart unitd and the unprivileged ones.
EXTRA=${EXTRA:-90}

shard_files() {
    ls test/test_*.py | LC_ALL=C sort |
        awk -v k="$1" -v n="$2" -v heavy="$HEAVY" -v extra="$EXTRA" '
        BEGIN {
            m = split(heavy, entry, /[ \n]+/)
            load[1] = extra
        }
        { have[$0] = 1; order[++files] = $0 }
        END {
            for (i = 1; i <= m; i++) {
                if (entry[i] == "") continue
                split(entry[i], e, ":")
                if (!(e[1] in have)) {
                    print "no such test file in HEAVY: " e[1] > "/dev/stderr"
                    exit 1
                }
                min = 1
                for (s = 2; s <= n; s++) if (load[s] + 0 < load[min] + 0) min = s
                owner[e[1]] = min
                load[min] += e[2]
            }
            r = 0
            for (i = 1; i <= files; i++) {
                f = order[i]
                if (!(f in owner)) owner[f] = r++ % n + 1
                if (owner[f] == k) print f
            }
        }'
}

run_tests() {
    k=$1
    n=$2
    rc=0

    cp build/fake_upstream build/fake_otlp /usr/local/bin/
    # unitd discovers the modules as an unprivileged user.
    chmod -R a+rX .
    export TZ=Asia/Kolkata

    files=$(shard_files "$k" "$n")
    echo "shard $k of $n:" $files

    # shellcheck disable=SC2086
    pytest -rs --print-log --unsafe --durations=40 $files || rc=1

    if [ "$k" = 1 ]; then
        # shellcheck disable=SC2046
        pytest -rs --print-log --restart --port 18080 \
            $(grep -v '^#' .github/scripts/restart-tests.txt) \
            test/test_quit_request.py || rc=1

        # test_capget_fallback.py and test_unprivileged_user_error need a
        # unitd that is not root.
        adduser -D ci
        su ci -c 'pytest -rs --print-log -p no:cacheprovider \
            test/test_capget_fallback.py test/test_configuration.py' || rc=1
    fi

    return $rc
}

case ${1:-} in
deps)   deps ;;
build)  build ;;
files)  shard_files "$2" "$3" ;;
test)   run_tests "$2" "$3" ;;
*)      echo "usage: $0 deps|build|files K N|test K N" >&2; exit 2 ;;
esac
