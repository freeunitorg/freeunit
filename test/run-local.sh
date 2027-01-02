#!/bin/sh
# run-local.sh — runs FreeUnit tests inside a Docker container
# mirrors pkg/docker/template.Dockerfile for build process
#
# Usage:
#   ./run-local.sh [OPTIONS] [MODULE...]
#
# Options:
#   -m MODULE   Module to test (unit, python, php, go, java, node, perl,
#               ruby, wasm, wasm-wasi-component)
#               Default: unit (runs full test suite)
#   -t TEST     Test path to run (repeatable)
#               Examples: test_tls.py  test_tls.py::test_tls_certificate_change
#   -n          Dry-run — print commands, do not execute
#   -h          Show this help
#
# Examples:
#   ./run-local.sh                          # full test suite
#   ./run-local.sh python                   # Python tests only
#   ./run-local.sh php                      # PHP tests only
#   ./run-local.sh -t test_tls.py           # single test file
#   ./run-local.sh -t test_tls.py::test_tls_certificate_change  # single test
#   ./run-local.sh -t test_a.py -t test_b.py  # multiple test files
#   ./run-local.sh unit python php          # multiple modules
#
# For pre-commit / PR static analysis (clang-ast): ./test/run-local-full.sh
#
# To force rebuild: docker rmi freeunit-test:local

set -eu

# pipefail is not in POSIX; use it when the shell supports it.
# shellcheck disable=SC3040
if (set -o pipefail) 2>/dev/null; then
    set -o pipefail
fi

# ---------------------------------------------------------------------------
# Defaults
# ---------------------------------------------------------------------------
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
IMAGE_NAME="freeunit-test:local"
DRY_RUN=false
TMP_DIR=""

# ---------------------------------------------------------------------------
# Known modules and their test paths (glob patterns for pytest)
# ---------------------------------------------------------------------------
KNOWN_MODULES="unit python go java node perl php ruby wasm wasm-wasi-component"

get_module_test() {
    case "$1" in
        unit) echo "test" ;;
        python) echo "test" ;;
        go) echo "test/test_go*" ;;
        java) echo "test/test_java*" ;;
        node) echo "test/test_node*" ;;
        perl) echo "test/test_perl*" ;;
        php) echo "test/test_php*" ;;
        ruby) echo "test/test_ruby*" ;;
        wasm) echo "test/test_wasm*" ;;
        wasm-wasi-component) echo "test/test_wasm-wasi-component*" ;;
        *) return 1 ;;
    esac
}

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
# A closed terminal makes echo fail with EIO. Under set -e that would end the
# EXIT trap before the cleanup, so a log line never fails.
log()  { echo "[$(date '+%H:%M:%S')] $*" || :; }
info() { log "INFO  $*"; }
err()  { log "ERROR $*" >&2; }

usage() {
    sed -n '/^# Usage:/,/^[^#]/{ /^#/s/^# \{0,3\}//p }' "$0"
    exit 0
}

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------
MODULES=""
MODULES_DISPLAY=""
TEST_ARGS=""

add_module() {
    if [ -z "$MODULES" ]; then
        MODULES="$1"
        MODULES_DISPLAY="$1"
    else
        MODULES="${MODULES}
$1"
        MODULES_DISPLAY="$MODULES_DISPLAY $1"
    fi
}

add_test_arg() {
    if [ -z "$TEST_ARGS" ]; then
        TEST_ARGS="$1"
    else
        TEST_ARGS="${TEST_ARGS}
$1"
    fi
}

while [ $# -gt 0 ]; do
    case "$1" in
        -m)
            case "${2:-}" in
                "" | -*) err "-m requires an argument"; exit 1 ;;
            esac
            add_module "$2"
            shift 2
            ;;
        -t)
            case "${2:-}" in
                "" | -*) err "-t requires an argument"; exit 1 ;;
            esac
            targ="$2"
            case "$targ" in
                test/*) ;;
                test_*) targ="test/$targ" ;;
            esac
            add_test_arg "$targ"
            shift 2
            ;;
        -n) DRY_RUN=true; shift ;;
        -h) usage ;;
        -*) err "Unknown option: $1"; exit 1 ;;
        *)
            if [ -z "$1" ]; then
                err "Unknown module: '$1'. Known: $KNOWN_MODULES"
                exit 1
            fi
            add_module "$1"
            shift
            ;;
    esac
done

# Defaults: no -t and no modules → run full unit test suite
if [ -z "$TEST_ARGS" ] && [ -z "$MODULES" ]; then
    MODULES="unit"
    MODULES_DISPLAY="unit"
fi

# Expand modules → test path patterns (only when -t not given)
if [ -z "$TEST_ARGS" ] && [ -n "$MODULES" ]; then
    while IFS= read -r m || [ -n "$m" ]; do
        [ -n "$m" ] || continue
        if tpath=$(get_module_test "$m"); then
            add_test_arg "$tpath"
        else
            err "Unknown module: '$m'. Known: $KNOWN_MODULES"
            exit 1
        fi
    done <<EOF
$MODULES
EOF
fi

# Populate positional parameters with final test arguments
set --
if [ -n "$TEST_ARGS" ]; then
    while IFS= read -r arg || [ -n "$arg" ]; do
        [ -n "$arg" ] && set -- "$@" "$arg"
    done <<EOF
$TEST_ARGS
EOF
fi

# ---------------------------------------------------------------------------
# Tmp copy — isolate source from live tree, avoid live-source mutation
# ---------------------------------------------------------------------------
prepare_tmp() {
    # Suffix outside the quotes: macOS /bin/sh (bash 3.2) fails to parse
    # "$(mktemp -d "${TMPDIR:-/tmp}/freeunit-test.XXXXXX)" — nested quotes
    # with text after the expansion inside a double-quoted comsub.
    TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}"/freeunit-test.XXXXXX)"
    if $DRY_RUN; then
        info "Dry-run: would copy project → $TMP_DIR (skipping)"
        return 0
    fi
    info "Copying project → $TMP_DIR"
    rsync -a --exclude='.git' --exclude='/build' "${PROJECT_DIR}/" "${TMP_DIR}/"
}

cleanup_tmp() {
    if [ -n "$TMP_DIR" ] && [ -d "$TMP_DIR" ]; then
        info "Removing tmp dir $TMP_DIR"
        # The test container runs as root (--privileged, isolation tests need
        # namespaces/cgroups), so build artifacts under $TMP_DIR are root-owned
        # and a host non-root `rm` would fail. Delete via a throwaway root
        # container instead; --user cannot be used on the test run itself.
        docker run --rm -v "$(dirname "$TMP_DIR"):/t" alpine \
            rm -rf "/t/$(basename "$TMP_DIR")" 2>/dev/null \
            || info "Tmp dir left at $TMP_DIR (manual rm needed)"
    fi
}
trap cleanup_tmp EXIT
# dash and ash skip the EXIT trap when a signal kills the shell; exit instead.
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 131' QUIT
trap 'exit 143' TERM

# ---------------------------------------------------------------------------
# Pre-flight
# ---------------------------------------------------------------------------
if ! command -v docker >/dev/null 2>&1; then
    err "docker not found in PATH"; exit 1
fi

info "============================================================"
info "FreeUnit local test run"
info "  Modules  : ${MODULES_DISPLAY:--}"
info "  Test args: $*"
info "  Dry-run  : ${DRY_RUN}"
info "============================================================"

# ---------------------------------------------------------------------------
# Build the test image if it doesn't exist
# ---------------------------------------------------------------------------
build_image() {
    if docker image inspect "$IMAGE_NAME" >/dev/null 2>&1; then
        info "Using cached image: $IMAGE_NAME"
        return 0
    fi

    info "Building test image: $IMAGE_NAME"

    DOCKERFILE="$(mktemp /tmp/Dockerfile.test.XXXXXX)"

    # Note: <<'EOF' — no shell expansion; $@, $(...) are literal for Docker/bash
    cat > "$DOCKERFILE" <<'EOF'
FROM python:3.14-slim-trixie

LABEL org.opencontainers.image.title="FreeUnit (test)"
LABEL org.opencontainers.image.vendor="FreeUnit Community <team@freeunit.org>"

ENV DEBIAN_FRONTEND=noninteractive \
    CARGO_HOME=/usr/src/unit/cargo \
    RUSTUP_HOME=/usr/src/unit/rustup \
    PATH=/usr/local/go/bin:/usr/src/unit/cargo/bin:/usr/local/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin

RUN set -ex \
    && apt-get update \
    && apt-get install --no-install-recommends --no-install-suggests -y \
         ca-certificates git build-essential libssl-dev openssl libpcre2-dev \
         zlib1g-dev libzstd-dev libbrotli-dev curl wget pkg-config pkgconf \
         libclang-dev cmake python3-pytest python3-openssl sudo procps \
    && export RUST_VERSION=1.101.0 \
    && export RUSTUP_HOME=/usr/src/unit/rustup \
    && export CARGO_HOME=/usr/src/unit/cargo \
    && export PATH=/usr/src/unit/cargo/bin:$PATH \
    && dpkgArch="$(dpkg --print-architecture)" \
    && case "${dpkgArch##*-}" in \
         amd64) rustArch="x86_64-unknown-linux-gnu"; rustupSha256="6aeece6993e902708983b209d04c0d1dbb14ebb405ddb87def578d41f920f56d" ;; \
         arm64) rustArch="aarch64-unknown-linux-gnu"; rustupSha256="1cffbf51e63e634c746f741de50649bbbcbd9dbe1de363c9ecef64e278dba2b2" ;; \
         *) echo >&2 "unsupported architecture: ${dpkgArch}"; exit 1 ;; \
       esac \
    && url="https://static.rust-lang.org/rustup/archive/1.27.1/${rustArch}/rustup-init" \
    && curl -L -O "$url" \
    && echo "${rustupSha256} *rustup-init" | sha256sum -c - \
    && chmod +x rustup-init \
    && ./rustup-init -y --no-modify-path --profile minimal --default-toolchain $RUST_VERSION --default-host ${rustArch} \
    && rm rustup-init \
    && rustup --version && cargo --version && rustc --version \
    && goArch="$(dpkg --print-architecture)" \
    && goVer="$(curl -fsSL 'https://go.dev/dl/?mode=json' \
                | grep -oE '"version": *"go[0-9.]+"' | head -n1 \
                | grep -oE 'go[0-9.]+')" \
    && curl -fsSL "https://go.dev/dl/${goVer}.linux-${goArch}.tar.gz" \
         | tar -C /usr/local -xz \
    && /usr/local/go/bin/go version \
    && mkdir -p /usr/lib/unit/modules /usr/lib/unit/debug-modules \
    && adduser --system --group --no-create-home unit

WORKDIR /unit

# Source is mounted via -v at runtime. Build happens here.
# $@ receives test path args from `docker run IMAGE <args>`.
# Unquoted $@ → word-split + glob-expand (handles test/test_go* patterns).
ENTRYPOINT ["bash", "-c", "\
    set -ex && \
    NCPU=$(getconf _NPROCESSORS_ONLN) && \
    DEB_HOST_MULTIARCH=$(dpkg-architecture -q DEB_HOST_MULTIARCH) && \
    make -j $NCPU -C pkg/contrib .njs && \
    export PKG_CONFIG_PATH=$(pwd)/pkg/contrib/njs/build && \
    ./configure \
        --prefix=/usr \
        --statedir=/var/lib/unit \
        --control=unix:/var/run/control.unit.sock \
        --runstatedir=/var/run \
        --pid=/var/run/unit.pid \
        --logdir=/var/log \
        --log=/var/log/unit.log \
        --tmpdir=/var/tmp \
        --user=nobody \
        --group=nogroup \
        --openssl \
        --njs \
        --otel \
        --zlib \
        --zstd \
        --brotli \
        --libdir=/usr/lib/$DEB_HOST_MULTIARCH \
        --cc-opt=-fPIC \
        --tests \
        --modulesdir=/usr/lib/unit/debug-modules \
        --debug && \
    make -j $NCPU unitd && \
    ./configure python --config=/usr/local/bin/python3-config && \
    printf 'NXT_INCS += -I%s/pkg/contrib/njs/src -I%s/pkg/contrib/njs/build\\n' \
        $(pwd) $(pwd) >> build/Makefile && \
    make python3 && \
    if command -v go >/dev/null 2>&1; then \
        ./configure go --go-path=$(pwd)/build/go && \
        make go && \
        make go-install; \
    fi && \
    cargo build --release --manifest-path test/fake_upstream/Cargo.toml && \
    cp test/fake_upstream/target/release/fake_upstream /usr/local/bin/fake_upstream && \
    cargo build --release --manifest-path test/fake_otlp/Cargo.toml && \
    cp test/fake_otlp/target/release/fake_otlp /usr/local/bin/fake_otlp && \
    exec pytest-3 --print-log $@ \
", "bash"]

CMD ["test"]
EOF

    if $DRY_RUN; then
        info "Dry-run: would build with:"
        cat "$DOCKERFILE"
        rm -f "$DOCKERFILE"
        return 0
    fi

    docker build --file "$DOCKERFILE" --tag "$IMAGE_NAME" "${PROJECT_DIR}"
    rm -f "$DOCKERFILE"
}

# ---------------------------------------------------------------------------
# Run tests
# ---------------------------------------------------------------------------
run_tests() {
    info "Running: pytest-3 --print-log $*"

    if $DRY_RUN; then
        info "Dry-run: would execute:"
        echo "  docker run --rm --privileged -v ${TMP_DIR}:/unit -w /unit ${IMAGE_NAME} $*"
        return 0
    fi

    docker run --rm --privileged \
        --name "freeunit-test" \
        -v "${TMP_DIR}:/unit" \
        -w /unit \
        "${IMAGE_NAME}" \
        "$@"
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
prepare_tmp
build_image
run_tests "$@"
