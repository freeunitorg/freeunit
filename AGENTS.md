# Notes for coding agents

FreeUnit is a multi-process application server in C. Read
[CONTRIBUTING.md](CONTRIBUTING.md) for the build, test and commit rules and
[PRINCIPLES.md](PRINCIPLES.md) for the order of priorities.

## Code Review Rules

### Compatibility

- A configuration stored by an earlier release must still load after an
  upgrade. A new check may make the control API refuse a value, but at load
  time the same value gets a warning and a fallback.
- Processes and language modules share port message numbers and the layout of
  shared memory. Append a new message at the end. Do not reorder, renumber or
  resize what the other side already reads.

### Lifetime of requests, ports and timers

- A request can end by timeout, client disconnect or process exit while a
  queued work item, timer or RPC handler still points to it. Each deferred
  path must hold a reference, or be cancelled before the memory is released.
- An object that belongs to one event engine is changed on that engine only.
  Other threads post work to it or take the lock that guards the field.
- `NXT_AGAIN` or an error from a port write must not lose the message or leak
  its descriptor.

### What not to report

- Style, formatting and lint: CI checks them.
- A portability problem without the supported system, build option or kernel
  version on which it fails. Name it in the finding.
