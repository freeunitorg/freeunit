# FreeUnit principles

Use these principles to choose between two reasonable changes. They are for
everyone who writes or reviews a change, people and agents alike.

The rules are in [CONTRIBUTING.md](CONTRIBUTING.md),
[SECURITY.md](SECURITY.md), [EOL.md](EOL.md) and
[RELEASE-PROCESS.md](RELEASE-PROCESS.md), and they take precedence. If a
rule conflicts with a principle or with another rule, ask a maintainer to
decide and to correct the documents.

## Decision order

When two goals conflict, follow the higher one.

1. **Safety.** Protect traffic, data and credentials. Keep applications
   isolated from each other, even if sharing would save resources.
2. **Compatibility.** Keep documented behaviour across upgrades.
3. **Correctness.** Follow the specification and keep one source of truth
   for each decision.
4. **Simplicity.** Choose the smallest design that meets the first three.
5. **Delivery speed.** Ship promptly when the first four are met.

## 1. What started before an update starts after it

Within a release line, a stored configuration still loads and an
application still starts. Test both ways a configuration arrives: loaded
from the state directory and sent through the control API. For example,
[FreeUnit 1.37.2][headers] loads old response header settings with a
warning.

Language modules must match the version and debug setting of `unitd`.
Applications linked with libunit must match its version, so tell users when
to [rebuild them][rebuild].

## 2. Break a setup in two steps

A change that can break a working setup takes two releases:

1. In the current release line, keep the behaviour and write a warning to
   the log. Name the file or the setting, what to use instead and the
   release that will change it.
2. In the next minor release, make the check strict, change the behaviour or
   remove the interface.

Announce both steps in `CHANGES`. The [support rules](EOL.md#rules) ask the
same for a runtime that we drop. If a security fix cannot wait for the next
minor release, say in `CHANGES` what stops working and what to do.

## 3. Never fail silently

When the server refuses something, drops a value or falls back to another
way, the log says what, why and where: at start, or when it happens. A test
checks that line. Before the [compression configuration fix][compression],
the server accepted a setting, left compression off and wrote nothing.

Refuse an invalid configuration update with a message that helps to correct
it, and keep the last working configuration in service. Tell malformed input
from a valid extension of the protocol. Limit how often a message repeats,
and leave out credentials and other sensitive values.

## 4. A patch release holds only fixes

Security, reliability and regression fixes go into a patch release. New
public APIs, configuration keys and features wait for a minor release. An
urgent security release holds only the repair and the work needed to ship
it safely. New runtime images are a packaging exception, such as the
[PHP 8.6 images in 1.37.3][images].

A fix goes to `master` first. Its milestone says which patch release takes
it, and the fixes are then picked to the release branch together. Before you
announce a fix, check that the release contains it.

## 5. One change, with a test that can fail

Keep a fix, its regression test and its migration notes together. Keep
unrelated cleanup out, so that a maintainer can pick or revert the fix
alone.

Show that the test fails without the fix and passes with it. A check that
has never failed proves nothing. For a change with nothing to run, say why
and show the check you did. A `src/` change without a test uses the
[test exemption](CONTRIBUTING.md#code-style).

Feature work goes on beside bug fixing, because it uncovers old defects. Fix
such a defect in a change of its own, with its test, and do not leave it for
later inside the feature. When the same kind of defect comes up again, propose
a principle for it. Report a vulnerability
[privately](SECURITY.md) first.

## 6. Support each claim

A performance claim names the metric, the workload and the one change under
comparison. Repeat paired runs, reverse their order, and compare identical
builds to measure the noise. If noise hides the effect, say so, as the
[PCRE2 JIT benchmark](docs/pcre2-jit-benchmark.md) does. Report each
platform separately. A release claim links the raw numbers, the method and
the confidence interval.

A claim about support names what was tested. A package that exists and a
version that CI tests are different facts: the [test matrix][matrix] samples
some runtimes. Take support dates from [EOL.md](EOL.md) and its
[data](pkg/eol.json).

Keep evidence about a vulnerability private during
[coordinated disclosure](SECURITY.md#disclosure-policy).

## 7. Keep the core small

Before you add a dependency, an abstraction or a setting, name the user
need, the alternatives that exist and who will maintain it. Prefer a
mechanism that is already there.

When two code paths are necessary, say how the server selects between them
and test both, as with the
[PCRE2 interpreter fallback](docs/pcre2-jit.md). For a temporary path, name
the release that removes it.

## 8. Ship documentation with the change

Update the documentation together with the behaviour. For a change that an
operator can see, edit `docs/changes.xml` and
[regenerate CHANGES](RELEASE-PROCESS.md#the-changes-file). Say what to do
before the upgrade. An editorial correction can stand alone.

## 9. Maintainers decide

A maintainer decides what to merge, selects the release commit and starts
the publication. A review by an agent or a bot is advice, not an approval.
Merges, release tags, organization settings and credentials stay under human
control. Give a job write access only when an approved operation needs it.

## 10. Share the work

Propose a change that other users need to
[freeunitorg/freeunit](https://github.com/freeunitorg/freeunit). Send a
change to an external dependency to its own project.

Experiments live in
[freeunitorg/freeunit-exp](https://github.com/freeunitorg/freeunit-exp).
Give each one an owner and a review date. Then propose the result here, or
archive it with what you learned. Label experimental artifacts, as the
[unreleased PHP images][nightly] are.

## In review

Ask three questions:

1. What changes for users, and which principle guides the choice?
2. Which evidence supports the change? What failed, passed or was skipped?
3. Does the change need an exception? Name the principle, the alternatives
   and the risk that remains.

Before the merge, record an exception and the maintainer's acceptance in the
pull request or commit. During coordinated disclosure, keep that record
private. An exception cannot override a rule.

Review these principles at each minor release. Keep at most ten. Add one only
when the same decision has come up more than once, and remove one that no
longer guides a decision.

[headers]: https://github.com/freeunitorg/freeunit/blob/1.37.2/CHANGES#L70-L77
[rebuild]: https://github.com/freeunitorg/freeunit/blob/1.37.3/CHANGES#L558-L564
[images]: https://github.com/freeunitorg/freeunit/blob/1.37.3/CHANGES#L209-L218
[compression]: https://github.com/freeunitorg/freeunit/commit/a9cfb082243da5887b6edc919d6dd2a1509438eb
[nightly]: README.md#scheduled-images-for-unreleased-php
[matrix]: .github/scripts/test-matrix.sh
