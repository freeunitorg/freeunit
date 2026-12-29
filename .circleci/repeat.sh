#!/bin/sh

# TEMPORARY, not for merge: the tests which failed in the full macOS run and
# are not in the earlier macOS report, one at a time, against this tree and
# against 1.37.3 (with the tests of this tree).

set -u

git fetch -q origin tag 1.37.3
git worktree add -q --detach /tmp/v1373 1.37.3

tests="
test/test_app_start_timeout.py::test_app_start_timeout_default_is_unbounded
test/test_app_start_timeout.py::test_app_start_timeout_slow_worker_adopted
test/test_app_start_timeout.py::test_app_start_timeout_slow_worker_survives_a_quit
test/test_asgi_websockets_frame_alloc.py::test_asgi_websockets_frame_alloc_fails
test/test_asgi_websockets_unsent_tls.py::test_asgi_websockets_tls_send_timeout_frame_header
test/test_asgi_websockets_worker_exit.py::test_asgi_websockets_worker_exit
test/test_asgi_websockets_wrong_pool.py::test_asgi_websockets_tls_split_frame_header
test/test_fake_upstream_proxy_chunked_response.py::test_proxy_chunked_response_client_abort
test/test_fake_upstream_proxy_chunked_response.py::test_proxy_chunked_response_tls
test/test_php_compression.py::test_php_compression_identity_refused_already_coded
test/test_php_server_variables.py::test_php_server_variables_https
test/test_python_held_request_resend.py::test_python_held_request_live_process
test/test_python_stuck_request.py::test_python_stuck_request_max
test/test_static.py::test_static_conditional_etag_weak_within_mtime_second
"

py="$(brew --prefix python@3.14)"
"$py/bin/python3.14" -m venv /tmp/venv
/tmp/venv/bin/pip install -q -r test/requirements.txt

cargo build -q --release --manifest-path test/fake_upstream/Cargo.toml
sudo mkdir -p /usr/local/bin
sudo cp test/fake_upstream/target/release/fake_upstream /usr/local/bin/

chmod o+x "$HOME"

src="$PWD"
cp -R "$src/test/." /tmp/v1373/test/

for tree in "$src" /tmp/v1373; do
    cd "$tree" || exit 1
    {
        cc_opt=""
        ld_opt=""
        for name in openssl@3 pcre2 zlib zstd brotli; do
            dir="$(brew --prefix "$name")"
            cc_opt="$cc_opt -I$dir/include"
            ld_opt="$ld_opt -L$dir/lib -Wl,-rpath,$dir/lib"
        done
        ./configure --openssl --zlib --zstd --brotli \
            --cc-opt="$cc_opt" --ld-opt="$ld_opt"
        gmake -j6
        ./configure python --config="$py/bin/python3.14-config" \
            --lib-path="$py/Frameworks/Python.framework/Versions/3.14/lib"
        gmake -j6 python3.14
        ./configure php --module=php --config="$HOME/php-embed/bin/php-config" \
            --lib-path="$HOME/php-embed/lib"
        gmake -j6 php
    } > /tmp/build.log 2>&1 || { tail -n 30 /tmp/build.log; exit 1; }

    echo "==================== $tree, $(git log -1 --format=%h)"
    for t in $tests; do
        short="${t##*::}"
        # shellcheck disable=SC2016
        sudo sh -c 'ulimit -n 10240
            exec env TMPDIR=/tmp OBJC_DISABLE_INITIALIZE_FORK_SAFETY=YES \
                /tmp/venv/bin/pytest -o addopts= -q -rfE --tb=short "$1"' \
            sh "$t" > /tmp/one.log 2>&1
        echo "== $short: exit $? $(tail -n 1 /tmp/one.log | cut -c 1-120)"
        grep -E '^E ' /tmp/one.log | head -n 3 | cut -c 1-160
    done
done
