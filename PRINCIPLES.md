# FreeUnit principles

Use these principles to choose between two reasonable changes. The rules
are in [CONTRIBUTING.md](CONTRIBUTING.md), [SECURITY.md](SECURITY.md),
[EOL.md](EOL.md) and [RELEASE-PROCESS.md](RELEASE-PROCESS.md), and they
take precedence. If a rule conflicts with a principle or with another
rule, ask a maintainer to decide and to correct the documents.

## Decision order

When two goals conflict, follow the higher one.

1. **Safety.** Protect traffic, data and credentials.
2. **Compatibility.** Keep documented behaviour across upgrades.
3. **Correctness.** Follow the specification and keep one source of truth
   for each decision.
4. **Simplicity.** Choose the smallest design that meets the first three.
5. **Delivery speed.** Ship promptly when the first four are met.

## 1. Make upgrades predictable

A patch release keeps documented configuration, command-line, application
interface and HTTP behaviour. Test both loading a stored configuration and
editing it through the control API. If a fix must change either result,
describe the warning, migration and rollback. [FreeUnit 1.37.2][headers]
loaded old response header settings with a warning, and the control API
refused updates until operators removed them.

Language modules must match the version and debug setting of `unitd`.
Applications linked with libunit must match the version. So ship matching
packages and tell users to [rebuild those applications][rebuild]. Check
that the binary loads, not only that the API declarations match.

## 2. Keep patch releases focused on fixes

A patch release holds security, reliability and regression fixes. An
urgent security release holds only the repair and the work needed to ship
it safely. New public APIs, configuration keys and unrelated features wait
for a minor release.

New images are a packaging exception, such as the
[PHP 8.6 images in 1.37.3][images]. Name the runtime that needs them and
change only packaging.

Only the latest release line is
[supported](SECURITY.md#supported-versions). In the pull request, say
whether a fix goes to its release branch, and why. Track a backport
request separately from the backported commit. Before you announce a fix,
check that the release contains it.

## 3. Measure performance claims

Name the metric, the workload and the one change under comparison. Keep
all other build and runtime conditions the same. Repeat paired
measurements, reverse the run order and compare identical builds to
measure noise. Report each platform separately. A release claim links the
raw numbers, the method and the confidence interval.

If noise hides the effect, label the result exploratory, as the
[PCRE2 JIT benchmark](docs/pcre2-jit-benchmark.md) does.

## 4. Make each change independently reviewable

Keep a fix, its regression test and its migration notes together. Keep
unrelated cleanup, formatting and refactoring out, so that maintainers can
backport or revert the fix alone.

Show the assertion that fails before the fix and passes after it. The
[compression configuration fix][compression] reports the failure on the
old code and tests an upgrade from a stored configuration.

For a change with nothing to run, say why and show the check you did, such
as the rendered documentation. A `src/` change without a test uses the
[test exemption](CONTRIBUTING.md#code-style).

## 5. Bring shared changes back to FreeUnit

Propose a change that other users need to
[freeunitorg/freeunit](https://github.com/freeunitorg/freeunit). For a fix
on a maintained branch, record whether `master` needs it. Send a change to
an external dependency to its own project.

Give an experiment an owner and a review date. Then propose the result or
archive it with what you learned. Label experimental artifacts, as the
[unreleased PHP images][nightly] are.

## 6. Keep release decisions with maintainers

A maintainer reviews the diff, decides what to merge, selects the release
commit and starts the publication. Merges, server release tags,
organization settings and credentials stay under human control.

Give a job write access only when an approved operation needs it. For
example, when a maintainer pushes the server tag, the
[unitctl workflow](.github/workflows/unitctl.yml) creates the matching
`unitctl` tag and release, as the [release process][tag] says. Its other
jobs have read access only.

## 7. Make failures actionable

Reject invalid configuration updates with a useful diagnostic. Keep the
last working configuration serving traffic. After a rejected update, check
the [stored value][config] and send a request through the previous route.

Distinguish malformed input from a valid extension. Follow the protocol's
rules for forwarding, ignoring, rejecting or closing a connection. For
example, [HTTP field handling][fields] differs between a proxy and an
endpoint. Limit diagnostic volume and omit credentials and other sensitive
values. Document each fallback.

## 8. State what runtime support covers

Take support windows, grace periods and removal notices from the
[support rules](EOL.md#rules) and the [version data](pkg/eol.json). Name
who maintains the integration, who supplies runtime fixes and when to
review a runtime with no published end date.

Report package availability and CI coverage separately. The
[test matrix][matrix] samples Java and Node.js versions even on scheduled
runs, so name the versions tested.

## 9. Ship documentation with user-visible changes

Update the documentation and tests with the behaviour they describe. For
an operator-visible change, edit `docs/changes.xml` and
[regenerate CHANGES](RELEASE-PROCESS.md#the-changes-file), as the
[compression configuration fix][compression] did. Say what operators must
do before the upgrade. An editorial correction can stand alone.

Support a public claim with a released artifact, test, report or advisory.
Keep confidential evidence private during
[coordinated disclosure](SECURITY.md#disclosure-policy).

## 10. Keep the core small

Before you add a dependency, abstraction or setting, name the user need,
the existing alternatives and who will maintain it. Prefer an existing
mechanism that meets the need.

When two code paths are necessary, say how the server selects between
them and test both. The [PCRE2 interpreter fallback](docs/pcre2-jit.md)
keeps patterns usable when JIT compilation is unavailable. For a temporary
second path, say when it can be removed.

## 11. Break a setup in two steps

A change that can break a working setup takes two releases. In the current
release line, keep the behaviour and write a warning to the log. Name the
file or the setting, what to use instead and the release that will change
it. In the next minor release, make the check strict, change the behaviour
or remove the interface. Announce both steps in `CHANGES`, as the
[support rules](EOL.md#rules) ask for a runtime.

A configuration or an application that started before an update within a
release line must still start after it. If a security fix cannot wait for
the next minor release, say in `CHANGES` what stops working and what to do.

## 12. Never fail silently

When the server refuses something, drops a value or falls back to another
way, the log says what, why and where: at start, or when it happens. A test
checks that line. A missing line is a bug, even if the fallback works.
Before the [compression configuration fix][compression], the server
accepted a setting, left compression off and wrote nothing.

## Using these principles in review

Ask three questions:

1. What changes for users, and which principle guides the choice?
2. Which evidence supports the change? What failed, passed or was skipped?
3. If an exception is needed, which principle does it affect? What
   alternatives did you consider, and what risk remains?

Before the merge, record an exception and the maintainer's explicit
acceptance in the pull request or commit. During coordinated disclosure,
keep that record private. An exception cannot override a rule.

Review these principles at each minor release. Keep at most twelve, each
linked to a real decision or release. Remove obsolete guidance. Add a
principle only when the same decision has come up more than once.

[headers]: https://github.com/freeunitorg/freeunit/blob/1.37.2/CHANGES#L70-L77
[rebuild]: https://github.com/freeunitorg/freeunit/blob/1.37.3/CHANGES#L558-L564
[images]: https://github.com/freeunitorg/freeunit/blob/1.37.3/CHANGES#L209-L218
[compression]: https://github.com/freeunitorg/freeunit/commit/a9cfb082243da5887b6edc919d6dd2a1509438eb
[nightly]: README.md#scheduled-images-for-unreleased-php
[tag]: RELEASE-PROCESS.md#tag-the-release
[config]: test/test_conf_compressors_object.py
[fields]: https://www.rfc-editor.org/rfc/rfc9110.html#section-5.1
[matrix]: .github/scripts/test-matrix.sh
