# Notes for coding agents: tests

[README.md](README.md) describes the suite.

## Code Review Rules

- Two suites can run on one host with different `--port` values. A test finds
  processes, sockets, log lines and mounts of its own Unit instance only, and
  takes ports from `port_map`.
- A test that needs a module version, TLS, a kernel feature or a privilege
  skips when it is missing. Being root does not prove that `mount()` works.
- A test waits for a state or a log line, not for a fixed time, before it
  checks the result.
