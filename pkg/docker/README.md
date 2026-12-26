# FreeUnit Docker images

This directory contains Dockerfiles for all FreeUnit language variants and
a helper script (`build-local.sh`) for building them locally — mirroring
the behavior of `.github/workflows/release-docker.yml`.

## Security: PHP session upload progress

The PHP images set `session.upload_progress.enabled = 0` through the ini fragment
`/usr/local/etc/php/conf.d/zz-freeunit-security.ini`. The `RUN_php` value in the
`Makefile` creates the file. The command `make dockerfiles` copies the value into
`Dockerfile.php-*`.

The setting applies to every PHP application in the image. It also applies to the
applications that a user adds later through the control API. The `zz-` prefix makes
the file load last in `conf.d`, so it wins over the directives of the files that load
before it.

The PHP default is on, so the change removes the session upload progress feature
from the image. See `pkg/community/PHP.CVE.md` for the CVE map.

Check it in a built image:

```bash
docker run --rm --entrypoint sh ghcr.io/freeunitorg/freeunit:latest-php-8.5 \
    -c "php -i | grep -E '^session\.upload_progress\.enabled'"
# Expected: session.upload_progress.enabled => Off => Off
```

The target `make -C pkg/docker verify IMAGE=<tag>` checks a built image. It runs
the script `verify-php-cve.sh`. The script reads the PHP version, the PHP
thread safety, the libraries of the PHP module, the ini
setting `session.upload_progress.enabled`, the `libbrotli1` version and the
daemon version. The target expects the daemon version of the `version` file.
Pass `VERSION=<version>` to check another version. The release workflow runs
the target for the PHP images after the build and passes the version of the
release tag. A failing check stops the release, so the final and the floating
tags are not created.

```bash
make -C pkg/docker verify IMAGE=ghcr.io/freeunitorg/freeunit:latest-php-8.5
```

## PHP thread safety (ZTS and NTS)

From PHP 8.6 the official `php:<version>-cli-trixie` images have only the
thread-safe build (ZTS). FreeUnit keeps the non-thread-safe build (NTS) as the
default, as for PHP 8.3, 8.4 and 8.5, and offers ZTS as a separate image that
you choose explicitly:

| Image | PHP build | Base image |
|-------|-----------|------------|
| `php-8.3`, `php-8.4`, `php-8.5` | NTS | `php:<version>-cli-trixie` |
| `php-8.6` | NTS | `ghcr.io/freeunitorg/php-nts:8.6-cli-trixie` |
| `php-8.6-zts` | ZTS | `php:8.6-cli-trixie` |

The NTS base of PHP 8.6 is the docker-library recipe of the official image
with the two ZTS options removed (`pkg/docker/php-nts/`). It has the same
extensions and the same `docker-php-ext-install`, `docker-php-ext-enable` and
`pecl` workflow. The workflow `php-nts-base.yml` builds it for amd64 and
arm64, checks that it is NTS, has the embed SAPI and builds an extension, and
rebuilds it every week for Debian updates. A new PHP patch release is a new
recipe from `pkg/docker/php-nts/generate.sh`.

Choose `php-8.6-zts` only when you need ZTS, for example for an extension
that requires it. ZTS costs some throughput: in a local test of PHP 8.6.0 in
FreeUnit, a request that includes many files was 7 to 11% slower with ZTS.

What this means for an application:

- The configuration does not change. An application selects PHP by version:
  `"type": "php 8.6"`, or `"type": "php"` for the newest module.
- An extension must be built for the same PHP build. In an image made
  `FROM` a FreeUnit PHP image, `docker-php-ext-install` and `pecl install`
  do this. An NTS extension binary does not load in the `php-8.6-zts`
  image, and a ZTS one does not load in `php-8.6`.
- The FreeUnit PHP module works only with the `libphp` that it was built
  with. A ZTS `libphp` and an NTS one have different ABIs. Do not replace
  `libphp.so` in an image.

To see the build of an image:

```bash
docker run --rm --entrypoint php ghcr.io/freeunitorg/freeunit:latest-php-8.6 \
    -i | grep 'Thread Safety'
# Expected: Thread Safety => disabled  (php-8.6-zts: enabled)
```

`"zts_variant": true` in `pkg/eol.json` adds the `-zts` image of a version,
and `"nts_base"` names the NTS base of the plain image. The script
`verify-php-cve.sh` fails a `php-<version>` image that is not NTS and a
`php-<version>-zts` image that is not ZTS. The test workflow has a
`php-<version>-zts` leg that tests the module with the ZTS build.

## Initial configuration: `/docker-entrypoint.d/`

When `/var/lib/unit/` is empty, the entrypoint starts a temporary `unitd`,
applies the files in `/docker-entrypoint.d/`, stops it and then runs the
`CMD` of the image:

| File | What the entrypoint does |
|------|--------------------------|
| `*.pem` | PUT to `/certificates/<name>` |
| `*.js` | PUT to `/js_modules/<name>` |
| `*.json` | PUT to the whole `/config` |
| `*.sh` | runs it after the uploads, while the temporary `unitd` listens on `/var/run/control.unit.sock`; it must be executable |

What to know about it:

- **Use one `.json` file.**  Each one replaces the whole configuration, so
  with several only the last one stays.  The order is that of the
  directory, not of the names, and can change with the file system.
  Since 1.37.4 the entrypoint prints a warning that names the file that
  stays.
- **Change parts of the configuration from a `.sh` script**, not from a
  wrapper around `unitd`.  The script sees the environment of the
  container, so it can set the optional values:

  ```sh
  #!/bin/sh
  set -e
  sock=/var/run/control.unit.sock
  if [ -n "$STATIC_ROOT" ]; then
      curl -fsS -X PUT -d "\"$STATIC_ROOT\$uri\"" --unix-socket $sock \
          http://localhost/config/routes/0/action/share
  fi
  if [ -n "$BODY_TMP" ]; then
      curl -fsS -X PUT -d "{\"body_temp_path\": \"$BODY_TMP\"}" \
          --unix-socket $sock http://localhost/config/settings/http
  fi
  ```

  A PUT creates the last name of the path only: the second one needs
  `"settings": {}` in the `.json` file.  Scripts run in the order of the
  directory too, so use one script when the order matters.  A
  script that fails stops the container, so use `curl -f`.
- **It runs on an empty state only.**  After `docker restart`, or with
  `/var/lib/unit/` on a volume, `unitd` loads the stored configuration and
  no script runs, so a changed environment variable does not reach it.
- **The applications start twice when `spare` is not 0.**  The temporary
  `unitd` starts them as the final one does, so an ASGI `lifespan` startup
  runs in both.  With `"spare": 0` neither starts a process before the
  first request, so the startup runs once.
- **The control socket answers one request per connection.**  Each answer
  has `Connection: close` and the connection closes after it.  One `curl`
  per request works; a client that keeps its connection open has to open
  a new one for each request.

### Start an ASGI application with the configuration

The ASGI `lifespan` startup runs when an application process starts.
`unitd` starts `spare` processes with the configuration and the others on
requests.  Without `processes`, and with `"processes": N`, `spare` is the
same as `max`, so the processes start at once.  With `"spare": 0` the
first request starts the first process.  To run the startup at boot
without a request, keep `"spare": 1`, or leave `processes` out.

### Request bodies on a small tmpfs

A request body larger than `body_buffer_size` (16 KiB by default) goes to
an unlinked file in `settings.http.body_temp_path`, which is the `--tmpdir`
of `unitd` when it is not set: `/var/tmp` in these images.  When that
directory is a small tmpfs, or `/dev/shm`, large uploads fail when it is
full.  Point `body_temp_path` to a volume of the right size; the user
`unitd` runs as has to be able to write there.

## Security: CVE-2026-31431 (AF_ALG privilege escalation)

CVE-2026-31431 is a **kernel bug** (CVSS 7.8) — local privilege escalation via
`algif_aead` / `AF_ALG` socket interface. The kernel patch is the definitive
fix; the seccomp profile below is a **container-level mitigation** that blocks
the attack surface until the host kernel is patched.

All FreeUnit images ship `/usr/share/unit/seccomp-no-af-alg.json` — a seccomp
profile that blocks `socket(AF_ALG, ...)` (domain 38).

> **Important:** the profile is **not applied automatically**. You must pass
> `--security-opt seccomp=...` explicitly on every `docker run`. Without it,
> containers run with Docker's default profile only, which does not block AF_ALG.

**Profile design note:** uses `defaultAction: SCMP_ACT_ALLOW` with an explicit
deny rule. This is intentional — libseccomp ORs multiple `NE` conditions on the
same argument index, making an `ERRNO`-default + `NE`-allowlist approach
unreliable for blocking specific socket domains. Using `--security-opt` replaces
Docker's default profile entirely, so this profile blocks only AF_ALG by design.
Do not change to `SCMP_ACT_ERRNO` without re-running
`test/security/seccomp/test-af-alg.sh`.

Apply at runtime (path must be on the **host** filesystem, run from repo root):

```bash
# Option 1: use the profile from this repo directly
docker run --security-opt seccomp=pkg/docker/seccomp-no-af-alg.json \
    ghcr.io/freeunitorg/freeunit:latest-php-8.4

# Option 2: extract from a pulled image
CNAME=$(docker create ghcr.io/freeunitorg/freeunit:latest-minimal)
docker cp "$CNAME":/usr/share/unit/seccomp-no-af-alg.json ./seccomp-no-af-alg.json
docker rm "$CNAME"
docker run --security-opt seccomp=./seccomp-no-af-alg.json \
    ghcr.io/freeunitorg/freeunit:latest-php-8.4
```

Verify the profile is active (AF_ALG socket must be denied):

```bash
# Should exit with "Operation not permitted" — confirms AF_ALG is blocked
docker run --rm --security-opt seccomp=pkg/docker/seccomp-no-af-alg.json \
    ghcr.io/freeunitorg/freeunit:latest-python-3.13-slim \
    python3 -c "import socket; socket.socket(socket.AF_ALG, socket.SOCK_SEQPACKET)"
# Expected: PermissionError: [Errno 1] Operation not permitted

# Normal TCP socket must still work — confirms no regression
docker run --rm --security-opt seccomp=pkg/docker/seccomp-no-af-alg.json \
    ghcr.io/freeunitorg/freeunit:latest-python-3.13-slim \
    python3 -c "import socket; s = socket.socket(); s.close(); print('OK')"
# Expected: OK
```

Host-level workaround (unpatched kernels):

```bash
echo "install algif_aead /bin/false" | sudo tee /etc/modprobe.d/disable-algif.conf
sudo rmmod algif_aead 2>/dev/null || true
```

## Read-only root file system

The images run with `docker run --read-only` (`read_only: true` in Compose)
when the configuration is in the state directory.  No mount is needed.

Under `--read-only` Docker keeps `/dev` and `/dev/shm` writable and nothing
else.  `unitd` writes to four places:

| Path | What | When it is read-only |
|------|------|----------------------|
| `/var/run/control.unit.sock` | control socket | `unitd` exits: `bind(...) failed (30: Read-only file system)` |
| `/var/run/unit.pid` | pid file | `unitd` exits: `unable to create the pid file` |
| `/var/lib/unit/` | state: `conf.json`, `certs/`, `scripts/` | the stored configuration loads; a change through the control API is applied, answers 500 `Failed to store the configuration.` and is lost at restart |
| `/var/tmp/` | request bodies larger than `body_buffer_size` (16 KiB by default) | such a request gets a 500 |

So put the configuration into the image as `conf.json`, and move the socket,
the pid file and the temporary files to `/dev/shm`:

```dockerfile
FROM ghcr.io/freeunitorg/freeunit:latest-php-8.5
COPY config.json /var/lib/unit/conf.json
RUN mkdir -m 700 /var/lib/unit/certs /var/lib/unit/scripts
CMD ["unitd", "--no-daemon", \
     "--control", "unix:/dev/shm/control.unit.sock", \
     "--pid", "/dev/shm/unit.pid", \
     "--tmpdir", "/dev/shm"]
```

```bash
docker run --read-only my-image
docker exec <container> \
    curl --unix-socket /dev/shm/control.unit.sock http://localhost/status
```

What to know about it:

- **`conf.json` replaces `/docker-entrypoint.d/`.**  The entrypoint applies
  the files in `/docker-entrypoint.d/` only when `/var/lib/unit/` is empty.
  It does so through a temporary daemon, which has to store the result: with
  a read-only state the PUT answers 500 and the container stops.  With
  `conf.json` in the state the entrypoint starts `unitd` once.  The listeners
  open one time, and no application starts twice.
- **Certificates and njs modules go next to it.**  A PEM bundle (the
  certificate chain and the key) is the file `/var/lib/unit/certs/<name>`, a
  module is `/var/lib/unit/scripts/<name>`.  The configuration names them by
  `<name>`, as it does after an upload through the control API.
- **Create `certs/` and `scripts/` in your image.**  `unitd` creates them at
  start.  On a read-only state it cannot, and logs four `[alert]` lines at
  each start.  The base images do not ship the two directories: the
  entrypoint takes any file in `/var/lib/unit/` as a stored state and would
  skip `/docker-entrypoint.d/`.
- **A `conf.json` that fails does not stop the container.**  After a syntax
  error, a value that fails validation or a listener that cannot bind,
  `unitd` runs with an empty configuration.  The log has one `[alert]` for a
  syntax or validation error, and three for a listener that cannot bind: the
  `bind()` error, `failed to apply new conf` and
  `failed to apply previous configuration`.  Add a health check on the port
  of the application.
- **`/dev/shm` is memory.**  It holds 64 MB unless `--shm-size` (`shm_size:`
  in Compose) sets another size, and it counts against the memory limit of
  the container.  A request body that does not fit gets a 500.  For large
  uploads mount a volume or a tmpfs of the right size and name it with
  `--tmpdir`.
- **A tmpfs does the same job.**  With `--tmpfs /var/run` the socket and the
  pid file keep their default paths and the `CMD` of the image stays as it
  is; add `--tmpfs /var/tmp` for the request bodies.
- **Without root, give the state to that user.**  Add
  `RUN chown -R unit:unit /var/lib/unit` and `USER unit` to the Dockerfile
  above; `unit` is the 999:999 user of the image.  `unitd` has to read
  `conf.json` and `certs/`, and the keys in `certs/` must stay unreadable
  for others, so the directory keeps mode 700 and changes its owner.
  `/dev/shm` is world-writable with the sticky bit: it needs no mount and no
  `chown`.  A tmpfs is created root-owned; see
  `test/security/docker/README.md` for the ownership a non-root container
  needs there.
- **The control socket can have no file at all** (1.37.4 and later, Linux):
  `--control unix:@unit-control`, then
  `curl --abstract-unix-socket unit-control http://localhost/`.  An abstract
  socket has no file permissions.  The controller accepts root, the user
  `unitd` runs as and the `--control-user` / `--control-group` peers only,
  but every process in the network namespace can connect to the name, and
  can bind it while `unitd` does not run.  With `--network host` the
  namespace is the one of the host.

`test/security/docker/test-hardening.sh` runs the recipe, with and without
root, and the starts that have to fail: `/docker-entrypoint.d/` on a
read-only state, and a pid file that cannot be created.

## Prerequisites (Ubuntu 24.04 LTS)

### Docker Engine

```bash
# Remove any old Docker packages
sudo apt-get remove -y docker.io docker-doc docker-compose \
    docker-compose-v2 podman-docker containerd runc 2>/dev/null || true

# Add Docker's official apt repository
sudo apt-get update
sudo apt-get install -y ca-certificates curl
sudo install -m 0755 -d /etc/apt/keyrings
sudo curl -fsSL https://download.docker.com/linux/ubuntu/gpg \
    -o /etc/apt/keyrings/docker.asc
sudo chmod a+r /etc/apt/keyrings/docker.asc

echo \
  "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/docker.asc] \
  https://download.docker.com/linux/ubuntu \
  $(. /etc/os-release && echo "$VERSION_CODENAME") stable" | \
  sudo tee /etc/apt/sources.list.d/docker.list > /dev/null

sudo apt-get update
sudo apt-get install -y docker-ce docker-ce-cli containerd.io \
    docker-buildx-plugin docker-compose-plugin

# Allow running docker without sudo (re-login required)
sudo usermod -aG docker "$USER"
```

### GNU parallel (optional, for `-j N` parallel builds)

```bash
sudo apt-get install -y parallel
```

### apt-cacher-ng (optional, speeds up repeated builds)

Caches downloaded `.deb` packages locally — subsequent builds skip re-downloading
~100 MB of build tools per variant. Start once, works automatically:

```bash
docker run -d --name apt-cacher-ng --restart=always \
  -p 3142:3142 \
  -v apt-cacher-ng:/var/cache/apt-cacher-ng \
  sameersbn/apt-cacher-ng
```

`build-local.sh` detects apt-cacher-ng automatically (checks port 3142) and
passes it as an APT proxy via `--build-arg`. No configuration needed.

### Verify installation

```bash
docker version
docker buildx version
```

## Building images locally

```bash
cd pkg/docker
```

| Command | Description |
|---------|-------------|
| `./build-local.sh` | Build **all** variants, `nproc/2` in parallel |
| `./build-local.sh minimal php-8.5` | Build only the listed variants |
| `./build-local.sh -j4` | Build 4 variants in parallel (requires `parallel`) |
| `./build-local.sh -b minimal php-8.5` | Fast build via pre-built builder images (no apt/Rust download) |
| `./build-local.sh -b` | Fast build all builder-supported variants |
| `./build-local.sh -v 1.35.2` | Pin a specific FreeUnit version |
| `./build-local.sh -p linux/arm64` | Build for a specific platform |
| `./build-local.sh -p linux/amd64,linux/arm64 -j2` | Multi-arch build (requires buildx) |
| `./build-local.sh -n` | Dry-run — print commands without executing |

If apt-cacher-ng is running on port 3142, it is detected automatically and used
as an APT proxy — no flags needed.

### Options

```
-v VERSION   FreeUnit version string to pin (default: current git branch name)
-p PLATFORM  Target platform (default: host arch, e.g. linux/amd64)
-j N         Number of parallel builds (default: nproc/2)
-b           Builder mode — fast local builds via pre-built builder images
             Skips apt install and Rust download; supported: minimal, wasm, php-8.5
-n           Dry-run — print commands, do not execute
-h           Show help
```

### Builder mode (-b): fast local iteration

For `minimal`, `wasm`, and `php-8.5` variants, `-b` uses pre-built builder images
that already contain all build tools and Rust. This eliminates ~100 MB apt download
and ~70 MB Rust download per build — useful for iterating locally.

Builder images (`Dockerfile.builder-*`) are pulled from GHCR automatically, or
built locally on first use if unavailable:

```
Dockerfile.builder-trixie   →  ghcr.io/freeunitorg/freeunit-builder:trixie-rust1.95.0
Dockerfile.builder-php8.5   →  ghcr.io/freeunitorg/freeunit-builder:php8.5-rust1.95.0
```

The `local/` subdirectory contains the corresponding multi-stage Dockerfiles used
with `-b`. These files are **not** used by CI — the GitHub Actions workflow always
uses single-stage `Dockerfile.*` files without builder images.

### Logs

Each build writes a log to `pkg/docker/build-logs/<variant>.log`.
A summary (OK / FAILED) is printed at the end.

## Available variants

| Variant | Base image |
|---------|-----------|
| `minimal` | debian:trixie-slim |
| `wasm` | debian:trixie-slim |
| `go-1.25` | golang:1.25 |
| `go-1.26` | golang:1.26 |
| `go-1.27` | golang:1.27 |
| `java-17` | eclipse-temurin:17-jdk-resolute |
| `java-21` | eclipse-temurin:21-jdk-resolute |
| `java-25` | eclipse-temurin:25-jdk-resolute |
| `java-26` | eclipse-temurin:26-jdk-resolute |
| `java-27` | eclipse-temurin:27-jdk-resolute |
| `node-22` | node:22 |
| `node-24` | node:24 |
| `node-26` | node:26 |
| `perl-5.38` | perl:5.38 |
| `perl-5.40` | perl:5.40 |
| `perl-5.42` | perl:5.42 |
| `perl-5.44` | perl:5.44 |
| `php-8.3` | php:8.3-cli |
| `php-8.4` | php:8.4-cli |
| `php-8.5` | php:8.5-cli-trixie |
| `php-8.6` | ghcr.io/freeunitorg/php-nts:8.6-cli-trixie (NTS) |
| `php-8.6-zts` | php:8.6-cli-trixie (thread-safe, ZTS) |
| `python-3.12` | python:3.12 |
| `python-3.12-slim` | python:3.12-slim |
| `python-3.13` | python:3.13 |
| `python-3.13-slim` | python:3.13-slim |
| `python-3.14` | python:3.14 |
| `python-3.14-slim` | python:3.14-slim |
| `python-3.15` | python:3.15 |
| `python-3.15-slim` | python:3.15-slim |
| `ruby-3.3` | ruby:3.3 |
| `ruby-3.4` | ruby:3.4 |
| `ruby-4.0` | ruby:4.0 |

## Alpine / musl allocator note

On musl (Alpine) FreeUnit uses 12 to 17 percent more server CPU per request
than on glibc, and the extra is system time: musl's allocator returns freed
blocks to the kernel at once, so steady-state allocations cost `mmap`,
`munmap` and page faults on every request. In the router this is largely
fixed since 1.37.1 (per-thread reuse of freed pool clusters); under Drupal
the gap lives in PHP's own allocations and preloading another allocator
closes it. Measured on Drupal 12 `/user/login` (arm64):

| variant | system us/req | page faults/req |
|---------|--------------|-----------------|
| musl mallocng | 1162 | 199 |
| musl + `LD_PRELOAD=libjemalloc.so.2` | 479 | 48 |
| glibc (Debian, same host) | 496 | 1.4 |

mimalloc (v3, built from source; the Alpine package ships v2) measures the
same way. The preload must reach every process of the instance — unitd and
all application workers — e.g. `Environment=LD_PRELOAD=...` in the service
file or `-e LD_PRELOAD=...` on `docker run`. Memory use of the preloaded
allocator was measured next to CPU in
https://github.com/freeunitorg/freeunit/issues/688 before choosing one.

Limitation: the preload travels through the environment, so it has no effect
where secure execution drops it — a set-id unitd or a unitd binary with file
capabilities (for example to bind privileged ports that way) keeps mallocng
with no warning. The test suite checks the same rule in
`test/test_capget_fallback.py:152-175`. Linking the allocator at build time
is the alternative for such deployments.

## Reference build environment

Measured full build (all 23 variants, `./build-local.sh`) on the maintainer's local machine:

| Parameter | Value |
|-----------|-------|
| CPU | AMD Ryzen 7 5700X — 8 cores / 16 threads |
| RAM | 32 GiB |
| Storage | NVMe SSD |
| Docker | 29.5.0, `overlay2` |
| Parallelism | 8 builds in parallel (`-j 8`, default `nproc/2`) |
| APT cache | apt-cacher-ng on port 3142 (auto-detected) |
| **Total time** | **~58 min** (23 variants, cold Docker layer cache) |

With apt-cacher-ng, repeated builds that share base layers are significantly faster.
Builder mode (`-b`) for `minimal`, `wasm`, and `php-8.5` cuts those three variants to
~2–3 min each by skipping apt and Rust downloads entirely.

### Build flags

`--cc-opt` and `--ld-opt` are the CFLAGS and LDFLAGS of `dpkg-buildflags`.
The hardening flags come from `./configure --hardening=default` (see `auto/cc/hardening`),
including `-D_FORTIFY_SOURCE`, which `dpkg-buildflags` puts only in CPPFLAGS.
The build stops when `build/autoconf.data` has no `-D_FORTIFY_SOURCE` after configure.
Do not add the CPPFLAGS as well: their `-D_FORTIFY_SOURCE=2` makes the level 3 probe fail.
unitd and libunit are not fortified yet: `src/nxt_unix.h` undefines `_FORTIFY_SOURCE`
(https://github.com/freeunitorg/freeunit/issues/773).
The `-specs=` flags are removed. `unitd --version` stores the configure options, and they
would name `/usr/share/dpkg/no-pie-*.specs`. libdpkg-perl owns those files, and the image
purges it with the build packages. A module build that reuses the stored options then fails
with "cannot read spec file". With `-fPIC` and `-pie` set, the specs did nothing.

## CI workflow

The GitHub Actions workflow (`.github/workflows/release-docker.yml`) builds and pushes
multi-arch (`linux/amd64`, `linux/arm64`) images to GHCR (`ghcr.io/freeunitorg/freeunit`)
and Docker Hub (`docker.io/freeunitorg/freeunit`) on every release tag or via
`workflow_dispatch`.

`.github/workflows/docker-nightly.yml` builds FreeUnit master on a schedule for PHP
versions without a release image: `nightly-php-8.6` every night (from
`php:8.6-rc-cli-trixie`, `php:8.6-cli-trixie` once 8.6.0 is out) and `weekly-php-8.7`
every Monday (from a PHP built from php-src master by
`pkg/docker/nightly/Dockerfile.php-src`), each also with a
`<channel>-<variant>-YYYYMMDD` tag. It pushes to GHCR only, `linux/amd64` only. The
build and smoke job has a read-only token; a separate publish job holds
`packages: write` and runs only from `master`, on a schedule or on a dispatch with
`push=true`, never on `pull_request` or a dispatch of another branch. These images
are not for production.

### Rebuilding images when a base image changes

`.github/workflows/docker-refresh.yml` does this without a new FreeUnit release.
Every 6 hours it compares, for each variant in `pkg/eol.json`, the base image of
the latest release (from `pkg/docker` at the release tag) with the labels of the
published image `<version>-<variant>`
(`.github/scripts/docker-refresh-plan.sh`):

| Change | Rebuild |
|--------|---------|
| a new runtime patch release in the base (PHP 8.5.12 to 8.5.13) | at once |
| no published image for the variant | at once |
| a new base digest with the same runtime (an OS update) | the runs of the Monday schedule (UTC) |
| a base runtime below its floor (`min_patch` in `pkg/eol.json`) | never; the run shows a warning |

The plan reads the runtime release from the Env of the base image
(`PHP_VERSION`, `RUBY_VERSION` and so on).  The Perl base images have no
`PERL_VERSION`, so for the perl variants a new Perl release is only a new base
digest: they are rebuilt with the weekly OS updates, not within 6 hours.

The rebuild is a dispatch of `Release Docker Images` with the release tag and
the list of variants.  It is skipped while that workflow is running; the next
plan retries.  A manual dispatch of `Refresh Docker Images` has `dry_run` (on by
default: only write the plan to the run summary) and `include_base` (also
rebuild the OS-only changes now).

`Release Docker Images` builds from `pkg/docker` of the release tag, so a
rebuild keeps the build recipe of the release, and builds only the variants that
are both in the current `pkg/eol.json` and in the tag.  The runtime floor check
and the image checks come from the current branch.

### Rebuilding individual variants by hand

To rebuild without waiting for the plan, trigger `Release Docker Images` via
`workflow_dispatch` with:

- `tag`: the FreeUnit release tag to rebuild (e.g. `1.37.1`)
- `variants` *(optional)*: comma-separated list of exact variant names or language
  prefixes (e.g. `php` to rebuild `php-8.3`, `php-8.4`, `php-8.5`, or
  `php-8.5,python-3.14`); leave empty to build all variants in `pkg/eol.json`.

### Tagging and provenance policy

- **Floating tags** (`<version>-<variant>` and `latest-<variant>`, plus legacy
  `latest-<lang><ver>` aliases on GHCR): overwritten on rebuild so deployments
  pinning `1.37.1-php-8.5` automatically receive patched upstream runtimes while
  keeping FreeUnit core pinned to `1.37.1`.
- **Runtime version tag** (`<version>-<runtime>-<runtime version>[-slim|-zts]`,
  e.g. `1.37.2-php-8.5.13`, `1.37.2-python-3.13.9-slim` or
  `1.38.0-php-8.6.1-zts`): FreeUnit and the exact runtime patch release.  A
  rebuild with the same runtime (an OS update of the base) moves it.  `minimal`, `wasm` and the perl variants have none.
- **Immutable build-date tag** (`<version>-<variant>-<YYYYMMDD>`, e.g.
  `1.37.1-php-8.5-20261028`): published alongside the floating tags so users who
  require an immutable tag reference can pin a specific rebuild date (or pin by
  `@sha256:<digest>`).
- **Temporary per-arch tags** (`<version>-<variant>-amd64`,
  `<version>-<variant>-arm64`): set only after the image passes its checks (the
  build pushes it by digest, without a tag), merged into the multi-arch index and
  deleted in the `cleanup` job.
- **OCI annotations and labels**:
  - `org.opencontainers.image.version` — FreeUnit core release version (`1.37.1`)
  - `org.opencontainers.image.revision` — exact git commit SHA of the FreeUnit tag
  - `org.opencontainers.image.base.name` — canonical upstream base image reference
    (e.g. `docker.io/library/php:8.5-cli-trixie`)
  - `org.opencontainers.image.base.digest` — upstream base image `sha256` digest
    pulled at build time (`pull: true`)
  - `org.freeunit.runtime.version` — exact upstream runtime patch version detected
    from the base image (e.g. `8.5.12`)
- **Build provenance and SBOM**: `provenance: mode=max` and `sbom: true` attach
  SLSA provenance and SPDX SBOM attestations to the image index, and
  `SOURCE_DATE_EPOCH` (set to the FreeUnit tag commit timestamp) ensures
  reproducible compilation of `unitd` and modules per PR #626.
