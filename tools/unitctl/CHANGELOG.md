# Changelog

All notable changes to `unitctl` will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Changed
- The generated OpenAPI client is gone, and with it the unit-openapi crate and
  the Java and Maven build step. `status`, `listeners` and `apps restart` send a
  plain GET, the way `apps list` already did.
- `status`, `listeners` and `apps restart` print the object the control API
  returned, with its members in the server's order. Before, they printed it
  through generated models: the members came in the model's order, the
  applications in `status` and the listeners came in a random order, and a
  member the model did not name was dropped.
- An application name in `apps restart` is percent-encoded. A name with a space
  or a slash no longer makes the request fail before it is sent.
- unitctl is synchronous. A small HTTP/1.1 client over std sockets
  (`unit-client-rs/src/http1.rs`, with httparse) replaces tokio, futures, hyper,
  hyper-util, hyperlocal, hyper-rustls and http-body-util. The Docker calls use
  the same client on the Docker socket and replace bollard. regex and pbr are
  gone. `https://` control addresses still use rustls, with the system roots or
  the webpki roots.
- `instances new` reports the image pull as one stderr line for each layer
  whose status changes, instead of a progress bar.
- A transport error names its cause, for example "Connection refused (os
  error 111)" or "invalid peer certificate: UnknownIssuer". It said
  "client error (Connect)" before.
- An `execute` path that is not a valid URI path, such as one with a space, is
  an "HTTP error" instead of a panic.

### Fixed
- A control socket in the abstract namespace (`unix:@name`) is reached.
  unitctl used to look for a file named `@name` and reported that the socket
  was not found.

## [1.37.3] - 2026-11-27

### Security
- rustix 1.1.4 → 1.1.6 (RUSTSEC-2026-0486).
- url 2.5.8 → 2.5.9 (RUSTSEC-2026-0592).

### Changed
- Version bump to track the FreeUnit 1.37.3 release.

## [1.37.2] - 2026-11-09

### Security
- `unitctl` discovered a running unitd by its process title alone and trusted
  whatever matched. A local user could run a process titled `unit: main` and
  have `unitctl` act on their decoy; it now trusts only a unitd owned by the
  superuser or by the user running it.

### Changed
- Version bump to track the FreeUnit 1.37.2 release.
- sysinfo 0.39.6 → 0.40.1, with its default features off: only "system" and "user" are
  built, so the musl and aarch64 builds no longer need `statx()`. When the process list
  or the user list cannot be read, unitctl now prints "Failed to list processes" or
  "Failed to list users" and reports no processes or no user names.
- tokio 1.53.3 → 1.54.1, cc 1.10.0 → 1.11.1.

## [1.37.1] - 2026-10-28

### Security
- rustls-webpki 0.103.15 → 0.103.16 (RUSTSEC-2026-0382) and webpki-roots 1.0.8 → 1.0.10
  (RUSTSEC-2026-0381).

### Changed
- Version bump to track the FreeUnit 1.37.1 release.

## [1.37.0] - 2026-10-04

### Removed
- JSON5 input. A `.json5` configuration file is refused by name, as hjson and YAML already
  were, and the message names a converter. `edit` reads its temporary file as JSON, so a
  comment written in the editor is now a syntax error.

### Fixed
- `execute -m PUT -p /js_modules/<name>.js -f <file>.js` sends the module
  (`Content-Type: application/javascript`, body verbatim) instead of panicking with
  "Unknown input file type". A file whose type cannot be placed is refused with an error in
  both `execute` and `import` rather than aborting.
- A JSON configuration file is sent as it was written. It was parsed into a map and
  re-serialized, which silently merged duplicate member names and re-spelled numbers; the
  server now sees the file and reports a duplicate member with its line and column.
- `save` no longer tells the operator to restore a configuration that holds non-UTF-8 bytes
  with curl; the control API refuses such a configuration whichever client sends it, so the
  message now names the value that has to be corrected.

### Security
- rustls 0.23.42 → 0.23.45 (RUSTSEC-2026-0285, GHSA-2mjx-qc3c-rqvc), with aws-lc-rs 1.18.1,
  aws-lc-sys 0.45.0 and rustls-webpki 0.103.15.

### Changed
- Version bump to track the FreeUnit 1.37.0 release.

## [1.36.1] - 2026-08-28

### Fixed
- Control API error responses that carry a `location` object (byte offset, line and column for
  parse errors; the JSON Pointer `path` for validation errors) no longer fail to deserialise;
  `unitctl` now prints the server's `detail`, `suggestion` and location instead of a generic JSON
  decoding error.

### Changed
- Version bump to track the FreeUnit 1.36.1 release.
- The `/status` counters in the OpenAPI spec are declared `format: int64`, so the generated
  client models them as 64-bit instead of `i32`.

## [1.36.0] - 2026-07-16

### Added
- `KnownSize::into_full_body()` fallible API for materializing request bodies with proper error handling and actual Content-Length derivation.
- Unit tests for `KnownSize` body conversion, including error handling and short-read scenarios.
- Comprehensive test coverage for binary name lookup optimization.

### Changed
- **Dependencies updated to latest compatible versions:**
  - `base64`: 0.21 → 0.22
  - `bollard`: 0.17 → 0.21 (significant API refactoring)
  - `nu-json`: 0.112 → 0.113
  - `rand`: 0.8 → 0.9 (dev-dependency in unit-client-rs)
  - `sysinfo`: 0.30 → 0.39 (significant API changes)
  - `which`: 5.0 → 8.0
  - `tokio`: added `rt-multi-thread` feature

- **Request body handling**: `streaming_upload_deserialize_response` now uses `KnownSize::into_full_body()` to compute Content-Length from the materialized body, ensuring accuracy when declared sizes differ from actual bytes produced. I/O errors during body materialization are now surfaced instead of silently ignored.

- **Process filtering**: Optimized `UNITD_BINARY_NAMES` lookup in `find_unitd_processes()` by precomputing `OsString` wrappers once before the hot filter loop, reducing per-process allocations.

- **bollard v0.21 migration**:
  - Updated imports from `bollard::container::*` and `bollard::image::*` to `bollard::models::*` and `bollard::query_parameters::*`
  - Migrated `bollard::container::Config` → `bollard::models::ContainerCreateBody`
  - Converted to builder pattern for container/image options (`ListContainersOptionsBuilder`, `CreateImageOptionsBuilder`, etc.)
  - Updated enum types: `MountTypeEnum::BIND` → `MountType::BIND`

- **sysinfo v0.39 migration**:
  - `ProcessRefreshKind::new()` → `ProcessRefreshKind::nothing()`
  - Fixed process name handling (`process.name()` now returns `&OsStr`)
  - Fixed environment and command handling (`process.environ()` and `process.cmd()` return `&[OsString]`)

- **rand v0.9 migration**:
  - Updated imports: `rand::distributions` → `rand::distr`, `DistString` → `SampleString`
  - Replaced deprecated `rand::thread_rng()` with `rand::rng()`

### Fixed
- Non-exhaustive pattern match for `bollard::Error::LegacyClient` variant in error handling.
- Missing `bytes::Buf` trait import for the `.reader()` method in `unit_client.rs`.
- Silent truncation of request bodies on I/O errors in `KnownSize::Read` (now using `expect()` and fallible API).
- Incorrect Content-Length header when request body size differs from declared estimate.
- Compilation errors from major dependency version updates.

## [1.35.5] - 2026

### Previous releases
See earlier versions for additional change history.

[Unreleased]: https://github.com/freeunitorg/freeunit/compare/unitctl/1.37.3...HEAD
[1.37.3]: https://github.com/freeunitorg/freeunit/releases/tag/unitctl/1.37.3
[1.37.2]: https://github.com/freeunitorg/freeunit/releases/tag/unitctl/1.37.2
[1.37.1]: https://github.com/freeunitorg/freeunit/releases/tag/unitctl/1.37.1
[1.37.0]: https://github.com/freeunitorg/freeunit/releases/tag/unitctl/1.37.0
[1.36.1]: https://github.com/freeunitorg/freeunit/releases/tag/unitctl/1.36.1
[1.36.0]: https://github.com/freeunitorg/freeunit/releases/tag/unitctl/1.36.0
[1.35.5]: https://github.com/freeunitorg/freeunit/releases/tag/unitctl/1.35.5
