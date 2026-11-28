# Build image of FreeUnit for the Anthropic OSS Scanner
# (https://github.com/anthropics/oss-scanner).
#
# The scanner builds this file with the repository as the build context and
# with network access.  It then audits the image with no network.  So this
# file fetches everything that a build or a test needs.
#
# It makes three builds of the same checkout:
#
#   /src        a build as users run it, with debug symbols and no --debug,
#               with the C tests and the Python, PHP, Perl, Ruby, Java, Go
#               and Node.js modules.  The test suite of test/ runs here.
#   /src-asan   a --debug build of the core with AddressSanitizer and UBSan,
#               the C tests, and the Python and PHP modules.
#   /src-fuzz   the libFuzzer targets of fuzzing/, built with clang.
#
# .oss-scanner/threat_model.md says how to use them.  The WebAssembly modules
# and OpenTelemetry need a Rust toolchain and are not in the image.
#
# The two core builds must work: a failure there stops the image.  A language
# module, njs or the fuzz build that fails prints a WARNING line and does not
# stop the image.

FROM docker.io/library/debian:trixie

# The sanitizer options are those of .github/workflows/sanitize.yml.
ENV DEBIAN_FRONTEND=noninteractive \
    TZ=UTC \
    ASAN_OPTIONS=detect_leaks=0 \
    UBSAN_OPTIONS=print_stacktrace=1 \
    PKG_CONFIG_PATH=/src/pkg/contrib/njs/build

RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates build-essential pkg-config git curl openssl \
      libxml2-utils xsltproc \
      clang libclang-rt-dev llvm \
      gdb strace procps \
      libssl-dev libpcre2-dev zlib1g-dev libzstd-dev libbrotli-dev \
      python3 python3-dev python3-venv \
      php-cli php-dev libphp-embed \
      libperl-dev \
      ruby ruby-dev ruby-rack \
      default-jdk-headless \
      golang-go \
      nodejs npm node-gyp libnode-dev \
    && rm -rf /var/lib/apt/lists/*

# Scanner contract: the repository is the build context and lives at /src.
COPY . /src
WORKDIR /src

# The test suite needs a newer pytest and pyOpenSSL than Debian has.
RUN python3 -m venv /opt/venv \
    && /opt/venv/bin/pip install --no-cache-dir -r test/requirements.txt \
    && ln -s /opt/venv/bin/pytest /usr/local/bin/pytest \
    && pytest --version

# njs is fetched and built by pkg/contrib.
RUN make -C pkg/contrib .njs \
    || echo "WARNING: njs was not built; the builds below have no njs support"

# Two more copies of the tree, made before the first build.
RUN cp -a /src /src-asan && cp -a /src /src-fuzz

# 1. /src: the build as users run it.  It has no --debug: a debug build has
#    code paths that a release does not have.

# The njs include path goes into --cc-opt, because the language modules
# include the njs headers too and take no flags from pkg-config.
RUN if pkg-config --exists njs; then NJS=--njs; else NJS=; fi; \
    NJS_INC=$(pkg-config --cflags njs 2>/dev/null); \
    ./configure --tests --openssl --zlib --zstd --brotli $NJS \
      --cc-opt="-g -fno-omit-frame-pointer $NJS_INC" \
    && make -j"$(nproc)" \
    && make -j"$(nproc)" build/lib/libunit.a \
    && make -j"$(nproc)" tests \
    && make -j"$(nproc)" build/unit_app_test \
    && ./build/sbin/unitd --version

RUN ./configure python --config=python3-config && make -j"$(nproc)" python3 \
    || echo "WARNING: the Python module was not built"

RUN ./configure php && make -j"$(nproc)" php \
    || echo "WARNING: the PHP module was not built"

RUN ./configure perl && make -j"$(nproc)" perl \
    || echo "WARNING: the Perl module was not built"

RUN ./configure ruby --module=ruby && make -j"$(nproc)" ruby \
    || echo "WARNING: the Ruby module was not built"

RUN ./configure java --home=/usr/lib/jvm/default-java \
    && make -j"$(nproc)" java \
    || echo "WARNING: the Java module was not built"

RUN ./configure go --go-path= && make go-install \
    || echo "WARNING: the Go package was not built"

RUN ./configure nodejs && make node-local-install DESTDIR=node \
    || echo "WARNING: the Node.js package was not built"

# 2. /src-asan: the core and two modules with AddressSanitizer and UBSan,
#    as a --debug build.

WORKDIR /src-asan

RUN if pkg-config --exists njs; then NJS=--njs; else NJS=; fi; \
    NJS_INC=$(pkg-config --cflags njs 2>/dev/null); \
    SAN="-fsanitize=address,undefined"; \
    ./configure --cc=gcc --tests --debug --openssl --zlib --zstd --brotli \
      $NJS \
      --cc-opt="$SAN -fno-omit-frame-pointer -O1 -g $NJS_INC" \
      --ld-opt="$SAN" \
    && make -j"$(nproc)" unitd \
    && make -j"$(nproc)" build/lib/libunit.a \
    && make -j"$(nproc)" tests \
    && make -j"$(nproc)" build/unit_app_test \
    && ./build/sbin/unitd --version

RUN ./configure python --config=python3-config && make -j"$(nproc)" python3 \
    || echo "WARNING: the Python module was not built with the sanitizers"

RUN ./configure php && make -j"$(nproc)" php \
    || echo "WARNING: the PHP module was not built with the sanitizers"

# 3. /src-fuzz: the libFuzzer targets.

WORKDIR /src-fuzz

# The script does not check its own steps, so "-e" makes a failure visible.
RUN sh -e fuzzing/build-fuzz.sh \
    || echo "WARNING: the fuzz targets were not built"

# Cheap tests, so that the build log shows that the image works.  A failure
# here does not stop the image.  The logs stay in each build directory.

WORKDIR /src

RUN (timeout 300 ./build/tests > build/smoke-c-tests.log 2>&1; \
     echo "C tests: exit $?"); \
    (cd /src-asan && timeout 300 ./build/tests > build/smoke-c-tests.log 2>&1; \
     echo "C tests with sanitizers: exit $?"); \
    (timeout 900 pytest --print-log test/test_configuration.py \
       test/test_static.py test/test_routing.py test/test_njs.py \
       test/test_config_file.py test/test_unitd_options.py \
       > build/smoke-pytest.log 2>&1; \
     echo "test suite, core subset: exit $?"; \
     tail -n 1 build/smoke-pytest.log); \
    (timeout 900 pytest --print-log test/test_python_basic.py \
       test/test_php_basic.py test/test_perl_application.py \
       test/test_ruby_application.py test/test_go_application.py \
       test/test_node_application.py \
       test/test_java_application.py::test_java_application_cookies \
       > build/smoke-pytest-modules.log 2>&1; \
     echo "test suite, module subset: exit $?"; \
     tail -n 1 build/smoke-pytest-modules.log); \
    (cd /src-asan && timeout 600 pytest --print-log \
       test/test_python_basic.py test/test_php_basic.py \
       > build/smoke-pytest-modules.log 2>&1; \
     echo "test suite with sanitizers, module subset: exit $?"; \
     tail -n 1 build/smoke-pytest-modules.log); \
    ls build/lib/unit/modules/ /src-asan/build/lib/unit/modules/ \
       /src-fuzz/build/ 2>&1 | grep -v -E "\.(o|a|d)$"; \
    true
