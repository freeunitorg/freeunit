# How we would like patches made

## Size and scope of a fix

- Fix the cause, not only the reported request. If a shared helper has the
  defect, fix the helper and check its other callers.
- Keep the patch narrow all the same: no refactoring, no renames, no
  changes of style in lines that the fix does not need.
- Keep documented behaviour: configuration, command-line options and
  application interfaces (`PRINCIPLES.md`). If the fix must change it, say
  so, and say what happens to a stored configuration.
- One patch for one root cause. Make it apply to the `master` branch.

## Code style

- Follow the C style of the file that you change. `CONTRIBUTING.md` in the
  repository has the rules; the points below repeat the ones that matter
  most for a security fix.
- New code must compile with no warning under
  `./configure --hardening=strict`: no variable-length arrays, and
  `nxt_fallthrough;` in place of a fall-through comment.
- For sums and products of lengths that come from a client, an upstream,
  an application process, shared memory or a file, use `nxt_size_add()` and
  `nxt_size_mul()` from `src/nxt_checked.h`. They report an overflow.
- For records parsed from untrusted bytes, use `nxt_span_t` from
  `src/nxt_span.h` (`nxt_span_take()`, `nxt_span_copy()`). Do not write a
  new `p + n <= end` check by hand.
- A value that does not fit a protocol field is refused with a status. It
  is never cut.
- Few comments. Write one where the reason for the code is not clear from
  the code. Use short, simple sentences.

## Tests

- Add a regression test that fails before the fix and passes after it.
- A defect that a request can reach gets a test in the nearest file under
  `test/` (pytest). Take ports and temporary files as the tests beside it
  do.
- A defect in a helper gets a row in the C test table in
  `src/test/nxt_tests.c`.
- Say in the patch description which value the test shows before the fix.

## Changelog

- Add an entry to `docs/changes.xml`, at the top of the first section, with
  `type="security"` for a vulnerability and `type="bugfix"` otherwise.
- Do not edit `CHANGES` by hand. It is generated with
  `make -C docs changes`.

## Commit message

- Subject line with a component prefix, as in the history of the
  repository, in lower case and with no full stop. Two examples:
  `http: refuse a Host value with an empty host part` and
  `fix(http): reject control characters in request targets`.
- The body says what was wrong, under which condition, and what the fix
  does. Plain English, short sentences, no reproduction steps and no
  payloads.
