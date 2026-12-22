# FreeUnit Support Policy

FreeUnit supports each language runtime for **1 year after its upstream EOL date**,
and each OS version for **3 years after its upstream EOL date**.
This gives users time to migrate without being forced onto newer versions immediately.

EOL dates are tracked at [endoflife.date](https://endoflife.date).

## Runtime Support Matrix

| Runtime | Version | Upstream EOL | FreeUnit Drops |
|---------|---------|--------------|----------------|
| Go | 1.24 (EOL) † | Feb 2026 | Feb 2027 |
| Go | 1.25 (EOL) † | Aug 2026 | Aug 2027 |
| Go | 1.26 | Feb 2027 | Feb 2028 |
| Go | 1.27 | Aug 2027 | Aug 2028 |
| Java (JSC) | 17 (LTS) | Jan 2029 | Jan 2030 |
| Java (JSC) | 21 (LTS) | Sep 2031 | Sep 2032 |
| Java (JSC) | 25 (LTS) | Sep 2033 | Sep 2034 |
| Java (JSC) | 26 (EOL) † | Sep 2026 | Sep 2027 |
| Java (JSC) | 27 | Mar 2027 | Mar 2028 |
| Node.js | 22 (LTS) | Apr 2027 | Apr 2028 |
| Node.js | 24 (LTS) | Apr 2028 | Apr 2029 |
| Node.js | 26 (LTS) | Apr 2029 | Apr 2030 |
| Perl | 5.38 (EOL) † | Jul 2026 | Jul 2027 |
| Perl | 5.40 | Jun 2027 | Jun 2028 |
| Perl | 5.42 | Jul 2028 | Jul 2029 |
| Perl | 5.44 | Jul 2029 | Jul 2030 |
| PHP | 8.3 | Dec 2027 | Dec 2028 |
| PHP | 8.4 | Dec 2028 | Dec 2029 |
| PHP | 8.5 | Dec 2029 | Dec 2030 |
| PHP | 8.6 | Dec 2030 | Dec 2031 |
| Python | 3.12 | Oct 2028 | Oct 2029 |
| Python | 3.13 | Oct 2029 | Oct 2030 |
| Python | 3.14 | Oct 2030 | Oct 2031 |
| Python | 3.15 | Oct 2031 | Oct 2032 |
| Ruby | 3.3 | Mar 2027 | Mar 2028 |
| Ruby | 3.4 | Mar 2028 | Mar 2029 |
| Ruby | 4.0 | Mar 2029 | Mar 2030 |
| WebAssembly | — | no EOL | — |

## OS Support Matrix

| OS | Version | Upstream EOL | FreeUnit Drops | Default Python |
|----|---------|--------------|----------------|----------------|
| Fedora | 40 (EOL) † | 2025-05 | 2028-05 | 3.11 |
| Fedora | 41 (EOL) † | 2025-12 | 2028-12 | 3.12 |
| Fedora | 42 (EOL) † | 2026-05 | 2029-05 | 3.13 |
| Fedora | 43 | 2026-12 | 2029-12 | 3.14 |
| Fedora | 44 | 2027-06 | 2030-06 | 3.14 |
| Fedora | 45 | 2027-12 | 2030-12 | 3.15 |
| CentOS Stream | 9 | 2027-05 | 2030-05 | 3.11 |
| CentOS Stream | 10 | 2030-05 | 2033-05 | 3.13 |
| Amazon Linux | 2 (EOL) † | 2026-06 | 2029-06 | 3.7 ‡ |
| Amazon Linux | 2023 | 2029-06 | 2032-06 | 3.11 |
| Ubuntu (LTS) | 22.04 | 2027-06 | 2030-06 | 3.10 |
| Ubuntu (LTS) | 24.04 | 2029-05 | 2032-05 | 3.12 |
| Ubuntu (LTS) | 26.04 | 2031-05 | 2034-05 | 3.13 |
| Debian | 11 (bullseye) (EOL) † | 2024-08 | 2027-08 | 3.9 |
| Debian | 12 (bookworm) (EOL) † | 2026-07 | 2029-07 | 3.11 |
| Debian | 13 (trixie) | 2028-08 | 2031-08 | 3.13 |
| RHEL | 8 | 2029-05 | 2032-05 | 3.8 ‡ |
| RHEL | 9 | 2032-05 | 2035-05 | 3.11 |
| RHEL | 10 | 2035-05 | 2038-05 | 3.13 |
| Alpine | 3.20 (EOL) † | 2026-04 | 2029-04 | 3.12 |
| Alpine | 3.21 | 2026-11 | 2029-11 | 3.13 |
| Alpine | 3.22 | 2027-05 | 2030-05 | 3.13 |
| Alpine | 3.23 | 2027-11 | 2030-11 | 3.14 |
| Alpine | 3.24 | 2028-06 | 2031-06 | 3.14 |

† Past upstream EOL; in FreeUnit grace period.
‡ Default Python shipped by this OS is itself past upstream EOL. FreeUnit does not backport fixes to that Python version.

The "Upstream EOL" column is always the end of *standard* support, per the LTS
rule below — never an extended-maintenance date. Which endoflife.date field that
is depends on the vendor, so `pkg/eol/` picks per category: Ubuntu's `eol` is the
end of standard security maintenance (ESM excluded), while Debian's `eol` became
the end of **LTS** in September 2026, and the Debian Security Team's window — the
one this table tracks — moved to that API's `support` field.

## Dependency Support

Build-time and bundled libraries. These are **not** matrix variants — nothing in
Docker or CI derives an image from this table — so the 1-year grace rule does not
apply to them. Machine-readable copy: the `dependencies` key in `pkg/eol.json`.

† Bundled software that is already past upstream EOL. It carries no FreeUnit "drops"
date, because the grace policy applies to matrix variants, not to vendored jars; it
needs an upgrade or replacement decision instead.

| Dependency | Role | Floor / Version | Upstream EOL | Notes |
|------------|------|-----------------|--------------|-------|
| OpenSSL | TLS backend (`--openssl`) | 1.1.1 (floor) | Sep 2023 | The floor stays at 1.1.1 rather than 3.x because RHEL 8 still ships a vendor-patched 1.1.1 and Red Hat maintains it into 2029 -- from 2026-09 it is the last platform in the matrix still receiving vendor patches for it. Amazon Linux 2's ended 2026-06-30 and Debian 11's LTS ends 2026-08-31; both remain inside FreeUnit's own three-year post-EOL support window (see `_grace_os` in `pkg/eol.json`). Floor declared by the `auto/ssltls` probe (PR #224). |
| OpenSSL | tested ceiling | 3.5.10 (CI build) | Apr 2030 | `build-test.yml` builds it into `/opt/openssl-3.5` (`OPENSSL_VERSION`). 3.5 is the LTS line. It replaced 3.6.5, which reaches upstream EOL on 2026-11-01. |
| OpenSSL | tested ceiling | 4.0.x (Fedora 45) | May 2027 | The `hardening-strict-fedora` job builds against the `openssl-devel` of the `fedora:45` image, which moves with Fedora updates; the job log prints the exact version. Its gcc leg compiles with `-DOPENSSL_NO_DEPRECATED`, so any use of an API that OpenSSL deprecates fails the build. The nightly `openssl4` job (`nightly.yml`) also builds upstream 4.0.4 (`OPENSSL4_VERSION`) from source with the same define. |
| Apache Tomcat | Servlet/JSP/EL API + Jasper jars bundled by the Java module | 9.0.x | Mar 2027 ([no earlier than](https://tomcat.apache.org/whichversion.html)) | Bundled by `auto/modules/java`; independent of the JDK variant. |
| Eclipse Jetty | `jetty-util` / `jetty-server` / `jetty-http` jars bundled by the Java module | 9.4.58.v20250814 | **Aug 2025 (EOL)** † | Jetty 9.4 lost community support on 2025-08-14 and the bundled build is its last release. Needs an upgrade-or-replace decision — Jetty 10/11 are EOL too; 12.x is the supported line. |
| Eclipse ECJ (JDT batch compiler) | JSP compilation jar bundled by the Java module | 3.26.0 | none published | Tracks Eclipse releases; endoflife.date has no product for it. Pinned build is from Jun 2021; current is 3.42.0 (Jun 2025). |
| ClassGraph | classpath scanning jar bundled by the Java module | latest | — | No upstream EOL schedule; pinned and bumped as needed. |
| Wasmtime (C API) | WebAssembly runtime built by `pkg/contrib` and linked by the `wasm` module | 48.0.12 | Aug 2028 | Source tarball pin (`pkg/contrib/src/wasmtime/version`); the FreeUnit mirror holds `wasmtime-v48.0.12-src.tar.gz`, and its `SHA512SUMS` entry is the digest of the official release archive. The `Audit (cargo)` pins job queries OSV and gates the archived lock on the actual linked C API graph. Same 48.0.12 as the Rust pin below. Wasmtime 48 is an LTS line with 24 months of upstream support ([release process](https://docs.wasmtime.dev/stability-release.html)); the published EOL date is August 20, 2028. This bump closes RUSTSEC-2026-0691 through -0693 (wasmtime), and its source lock moves serde_json to 1.0.157, which closes RUSTSEC-2026-0649, -0650 and -0659. The 48.0.11 bump closed 17 advisories with IDs between RUSTSEC-2026-0629 and RUSTSEC-2026-0648 (14 against wasmtime, 3 against wasmtime-wasi-http). The 48.0.10 bump closed RUSTSEC-2026-0587 (wasmtime-wasi, Windows hosts only). The 48.0.9 bump closed RUSTSEC-2026-0566 through -0573. The 48.0.8 bump closed RUSTSEC-2026-0420 through -0424. The 48.0.7 bump closed RUSTSEC-2026-0350 through -0359, -0361 through -0364, and -0375 through -0379. The vendored lock retains reviewed exact-version exceptions for yanked chacha20 0.10.0 and Tokio 1.51.1 (RUSTSEC-2026-0386; no downstream AsyncFd callers found). Earlier security bumps are recorded in `pkg/eol.json` and #400. |
| Wasmtime (Rust crate) | WebAssembly runtime used by the `wasm-wasi-component` module | 48.0.12 | Aug 2028 | `src/wasm-wasi-component/Cargo.lock`, audited by the `Audit (cargo)` workflow on every lock. Bumped with the advisories it closes. Wasmtime 48 is an LTS line with 24 months of upstream support ([release process](https://docs.wasmtime.dev/stability-release.html)); the published EOL date is August 20, 2028. |

## Rules

- **Adding a runtime version:** when new upstream release reaches stable, FreeUnit adds
  it within one release cycle.
- **Adding an OS version:** when new OS release is available, FreeUnit adds it within
  one release cycle.
- **Dropping a version:** announced at least one release before removal. Noted in
  `CHANGES`.
- **Security-only mode:** versions within 6 months of the FreeUnit drop date receive
  security fixes only — no new features backported.
- **LTS runtimes (Java 17/21/25):** follow the upstream LTS schedule strictly.
- **Dependencies:** the floors in the Dependency Support section are not part of the
  EOL + grace policy; they track what FreeUnit builds and bundles, not what it ships
  as a variant.
- **A dependency pinned twice needs both rows.** Wasmtime is pinned once as a Rust
  crate and once as a source tarball, and only the crate is reachable by `cargo
  audit`. List every pin separately and say which one an automated check covers, so
  a gap between them is visible here rather than only in a lock file.
- **LTS OS (Ubuntu, RHEL, Debian):** 3-year extension applies to standard EOL, not
  extended security maintenance dates.

## Source of Truth

Machine-readable version data lives in [`pkg/eol.json`](pkg/eol.json).
The Docker CI matrix and RPM packaging are driven by this file.

## Reporting EOL Issues

If a runtime or OS version in the matrix has reached upstream EOL and is not yet listed here,
open an issue with the label `eol` at
[github.com/freeunitorg/freeunit/issues](https://github.com/freeunitorg/freeunit/issues).
