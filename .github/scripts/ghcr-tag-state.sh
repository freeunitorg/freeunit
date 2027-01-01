#!/bin/sh
# Say whether an image tag is published: prints "exists" or "missing".
# Any answer that does not prove one of the two is an error, so a failed
# lookup never leads to a tag being replaced.
#
# GHCR can answer "denied" or 403 for a package that does not exist yet.
# That counts as "missing" only when FIRST_PUBLISH is "true".
#
# Usage: ghcr-tag-state.sh IMAGE:TAG

set -eu

ref=${1:?usage: ghcr-tag-state.sh IMAGE:TAG}

if err=$(docker buildx imagetools inspect "$ref" 2>&1 >/dev/null); then
    echo exists
    exit 0
fi

case "$err" in
*"not found"*)
    echo missing
    ;;
*denied*|*"403 Forbidden"*)
    if [ "${FIRST_PUBLISH:-false}" != true ]; then
        echo "::error::$err" >&2
        echo "::error::If the package does not exist yet, run this" \
             "workflow by hand with \"first_publish\" set." >&2
        exit 1
    fi
    echo missing
    ;;
*)
    echo "::error::$err" >&2
    exit 1
    ;;
esac
