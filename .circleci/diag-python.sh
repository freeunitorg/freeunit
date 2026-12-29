#!/bin/sh

# TEMPORARY, not for merge: does the Python module load on macOS, in this
# tree and in 1.37.3, with and without the Objective-C fork safety switch?

set -u

git fetch -q origin tag 1.37.3
git worktree add -q --detach /tmp/v1373 1.37.3

ossl="$(brew --prefix openssl@3)"
pcre="$(brew --prefix pcre2)"
py="$(brew --prefix python@3.14)"

# The unprivileged processes of unitd must reach the build.
chmod o+x "$HOME"

for tree in "$PWD" /tmp/v1373; do
    (
        cd "$tree" || exit 1
        ./configure --openssl \
            --cc-opt="-I$ossl/include -I$pcre/include" \
            --ld-opt="-L$ossl/lib -Wl,-rpath,$ossl/lib -L$pcre/lib -Wl,-rpath,$pcre/lib"
        ./configure python --config="$py/bin/python3.14-config" \
            --lib-path="$py/Frameworks/Python.framework/Versions/3.14/lib"
        gmake -j6 && gmake -j6 python3.14
    ) > /tmp/build.log 2>&1 || tail -n 30 /tmp/build.log

    for user in runner root; do
        for objc in unset YES; do
            dir="$(mktemp -d /tmp/diag.XXXXXX)"
            chmod 755 "$dir"
            set -- "$tree/build/sbin/unitd" --no-daemon --statedir "$dir" \
                --modulesdir "$tree/build/lib/unit/modules" \
                --pid "$dir/pid" --log "$dir/log" --tmpdir "$dir" \
                --control "unix:$dir/sock"
            if [ "$objc" = YES ]; then
                set -- env OBJC_DISABLE_INITIALIZE_FORK_SAFETY=YES "$@"
            fi
            if [ "$user" = root ]; then
                set -- sudo "$@"
            fi
            "$@" &
            sleep 8
            echo "==================== RESULT $tree, $user, OBJC switch: $objc"
            sudo grep -E 'module:|alert|emerg|started' "$dir/log" | cut -c 21-220
            # Without a pid file, too: unitd may not get that far.
            sudo pkill -TERM -f "$dir" || echo "no unitd left to stop"
            sleep 2
            echo "left running:"
            sudo pgrep -lf unit || true
            sudo pkill -KILL -f 'unit: ' || true
            sudo pkill -KILL -f "$dir" || true
        done
    done
done

echo "==================== what the module and Python link to"
otool -L "$PWD"/build/lib/unit/modules/python3.14.unit.so
otool -L "$py/Frameworks/Python.framework/Versions/3.14/Python"
