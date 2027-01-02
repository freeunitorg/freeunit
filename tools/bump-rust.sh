#!/bin/sh
#
# Move FreeUnit to another Rust release.  rust-toolchain.toml is the source;
# the files that cannot read it are the "pin rust" rows of
# .github/scripts/version-sites, which check-version.sh checks.
#
# Usage: tools/bump-rust.sh [X.Y.Z]
#
# Without X.Y.Z it copies the version of rust-toolchain.toml to those files,
# for example after a Dependabot update of that file.

set -eu

cd "$(dirname "$0")/.."

new=${1:-$(sed -n 's/^channel = "\(.*\)"$/\1/p' rust-toolchain.toml)}

if ! printf '%s\n' "$new" | grep -Eqx '[0-9]+\.[0-9]+\.[0-9]+'; then
    echo "bump-rust: \"$new\" is not X.Y.Z" >&2
    exit 1
fi

tab=$(printf '\t')
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT

# Rewrite in place with cat, which keeps the mode of the file.
edit() {
    sed -E "s/($2)[0-9]+\.[0-9]+\.[0-9]+/\1$new/g" "$1" > "$tmp"
    cat "$tmp" > "$1"
}

edit rust-toolchain.toml 'channel = "'

while IFS="$tab" read -r path kind name prefix; do
    if [ "$kind" = pin ] && [ "$name" = rust ]; then
        edit "$path" "$prefix"
    fi
done < .github/scripts/version-sites

# A clean environment, because the Makefile takes an exported RUST_VERSION or
# VERSION.  -B rebuilds also the files that are newer than their sources.
env -i PATH="$PATH" make -s -B -C pkg/docker dockerfiles

sh .github/scripts/check-version.sh
