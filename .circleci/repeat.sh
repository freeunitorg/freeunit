#!/bin/sh

# TEMPORARY, not for merge: some Python tests, repeated, in this tree and in
# 1.37.3.  unitd runs as root, so it needs the Objective-C switch to load the
# Python module.

set -u

git fetch -q origin tag 1.37.3
git worktree add -q --detach /tmp/v1373 1.37.3

ossl="$(brew --prefix openssl@3)"
pcre="$(brew --prefix pcre2)"
py="$(brew --prefix python@3.14)"

"$py/bin/python3.14" -m venv /tmp/venv
/tmp/venv/bin/pip install -q -r test/requirements.txt

chmod o+x "$HOME"

for tree in "$PWD" /tmp/v1373; do
    cd "$tree" || exit 1
    {
        ./configure --openssl \
            --cc-opt="-I$ossl/include -I$pcre/include" \
            --ld-opt="-L$ossl/lib -Wl,-rpath,$ossl/lib -L$pcre/lib -Wl,-rpath,$pcre/lib"
        ./configure python --config="$py/bin/python3.14-config" \
            --lib-path="$py/Frameworks/Python.framework/Versions/3.14/lib"
        gmake -j6 && gmake -j6 python3.14
    } > /tmp/build.log 2>&1 || { tail -n 30 /tmp/build.log; exit 1; }

    i=1
    while [ "$i" -le 5 ]; do
        echo "==================== RUN $i in $tree, $(git log -1 --format=%h)"
        # The default limit of open files on macOS is too low for these.
        sudo sh -c 'ulimit -n 10240
            exec env TMPDIR=/tmp OBJC_DISABLE_INITIALIZE_FORK_SAFETY=YES \
                /tmp/venv/bin/pytest -o addopts= -q -rfE \
                test/test_asgi_websockets*.py' > "/tmp/run-$i.log" 2>&1
        echo "exit status $?"
        grep -E '^(FAILED|ERROR)|fds|Error| passed| failed' "/tmp/run-$i.log" \
            | cut -c 1-300 | head -n 40
        tail -n 5 "/tmp/run-$i.log" | cut -c 1-300
        i=$((i + 1))
    done
done
