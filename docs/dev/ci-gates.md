# CI Gates and Branch Protection

> Phase 7 Plan 07-08 (HARD-24). This document is the single source of truth
> for the GitHub branch-protection configuration on `main`. If this file
> drifts from the actual UI state, the file is authoritative — fix the UI.

## Purpose

**The Core Value is enforced on every pull request.** The CLI/LSP parity
tests are in the quick subset, so a PR that would cause LSP diagnostics,
formatting, or any other facade output to diverge from what `ironc`
produces on the CLI cannot merge. Every other gate (build,
sanitizers, SLOs, fuzzing, editor e2e) protects secondary invariants;
`parity` protects the *defining property* of the project.

Quoting CONTEXT §D-11 verbatim:

> Divergence means the LSP would lie to the user. There is no legitimate
> scenario where merging a divergent change is correct. If you think
> there is, open an issue explaining why; don't bypass the gate.

## When CI runs

| Event | What runs |
|---|---|
| Pull request | `quick` only (`.github/workflows/quick.yml`), on a GitHub-hosted runner, at most 15 minutes |
| Push to `main` | Delivery only: the development build of `release.yml` and its publication, the site (`pages.yml`), and what follows a Release run (`recover-development-release.yml`, `publish-extension.yml`) |
| By hand | Any test workflow, with its whole suite; Full CI (`full-ci.yml`) starts all of them |
| Release | Full CI on the commit to release, then the published release runs `release.yml` with its own `test` job and package checks ([release-runbook.md](release-runbook.md)) |
| Nightly | `leaks` |
| By hand only | `soak` and `fuzz`: runs of hours do not belong on the hosted runners, and the `prog_fuzz_*` tests are left out of the `CI` suite for the same reason |

The workflows run on GitHub-hosted runners. Before
pushing, run the tests of what you changed on your own machine:
`scripts/ci/quick.sh`, then the suites of the change (`ctest --test-dir
build -R ...`), or the whole Linux suite on the build server
([local-ci.md](local-ci.md)). Any test workflow can be started on a pushed
branch or tag:

```sh
gh workflow run ci.yml --ref <branch>                  # one workflow
gh workflow run full-ci.yml -f ref=<branch>            # every test workflow
gh workflow run full-ci.yml -f ref=<branch> -f long=true   # and leaks
```

**`Full CI: success` says that the workflows were started, not that they
passed.** Its only job starts them and ends; the result of each is its own
run, hours later for `CI`. From 2026-12-23 to 2026-12-25 every nightly Full
CI was a success while the `CI` run it had started failed, among other
things because main did not build on Windows (#3054). Read the runs of the
commit, which the run summary of Full CI names, and wait until none is
still going:

```sh
gh run list --commit <full sha> --event workflow_dispatch   # one line per workflow
gh run view <run id>                                        # the jobs of one that failed
```

The one to read first is `CI`: it holds the suite on Linux and macOS, the
Windows build and corpus, and the editor tests. A push to main has a second
place where a platform that no longer builds shows: the `Release` run of the
commit, which builds the development release on every platform. When it is
red the development channel stands still.

## Which build of main becomes the development release

A push to `main` builds the development release (`release.yml`, about a
quarter of an hour on five platforms) and `scripts/ci/publish_development.py`
publishes it under the tag `dev`. The script decides which build may replace
the published one (`Channel.forward`):

- the commit of the build is on `main`, and
- it is the commit of the published build or one after it.

It does not have to be the newest commit of `main` any more. That was the
rule until #1904: on a day with a merge every few minutes no build was still
the newest when it finished, and the channel stood still for hours. What is
still refused is a build of a commit `main` does not contain and a build of
an older commit than the published one (an old run started again), so the
channel never goes back. A published build whose commit `main` no longer
contains (after a rewrite of `main`) is replaced by any build of `main`.

`publish_development.py --retry RUN ATTEMPT COMMIT` starts the failed jobs of
a build again when its commit is still the newest of `main` and it has run
fewer than three times: most failed builds have nothing wrong in the tree (a
macOS runner GitHub never assigned, a download that did not answer). An
older build is left alone, the build of the commit after it replaces it.

`test_publish_development` (in the quick subset) tests both rules and what
an interrupted handoff leaves public.

## A manual run selects every suite

Path filters under `on:` do not apply to `workflow_dispatch`. The
workflows that consult the shared planner (`ci`, `coverage`, `parity`,
`v4-acceptance`, and the release-only `release` and `benchmark`) call
`ci-scope.yml`, and [ci_scope.py](../../scripts/ci/ci_scope.py) selects
every suite for any event other than a pull request or a push: the `Select
suites from the tested diff` step prints `A workflow_dispatch run selects
every suite`. Its path rules choose suites from a diff and apply only to a
pull request or a push event; the push run of `release.yml` passes
`full_release` and does not consult them. The other test workflows have no
selection of their own.

## The quick check

Every pull request runs the quick subset: the check `quick` of the workflow
`Quick` (`.github/workflows/quick.yml`, since #1791), on a GitHub-hosted
Linux runner, with a job limit of 15 minutes. The subset is held to five
minutes by its record (`test_quick_budget`); the run being checked fails
only when its tests took more than twice their recorded time adjusted
by the median of the individual time ratios (#2104, #2509).
That ratio is the one comparison with a time left in what a pull request
runs, by the operator's decision on #2104; a run over five minutes is
warned about and passes.
It is not selected by the diff: it runs for every change. It is the only
CI a pull request runs.

**The `Quick` check must be green on the exact commit before a pull request
merges.** That holds for every merge, `gh pr merge --admin` included:

- The pass belongs to the commit. After a push, a rebase or a merge of
  `origin/main` into the branch, wait for the check of the new head; a
  pass of an earlier commit of the branch does not count. `gh pr checks
  <n>` shows the check of the current head, and `gh pr view <n> --json
  headRefOid` the commit it belongs to.
- A red check stops the merge. A test of the subset that fails on unchanged
  main as well is a bug of main: file it and fix it first. A test that
  fails by the machine it runs on does not belong in any suite: file it
  and fix it by the rule below ("No test asserts on wall-clock time"), as
  was done with `test_borrow_why_time` (#1794, #1825); do not rerun the
  check until it happens to pass.
- A check that is still running, was cancelled or did not start is not a
  pass.
- Run it locally as well, after the last rebase (`scripts/ci/quick.sh`):
  it takes about a minute and says the same thing sooner.
- Read the `quick: skipped` lines of a green run: a skipped test is not a
  failure, and it checked nothing in that run (#1792).

The full suite runs by hand and in every release (Full CI, above). The
script first reads the file list of the
branch and fails when the branch takes back what main merged shortly before
it (#1778). [quick-tests.md](quick-tests.md) has the subset, its limit, the
rule and the times measured on the hosted runner.

`quick` is the required status check of the `main` ruleset (below). A
merge with `--admin` passes over the ruleset; the rule is then held by
whoever merges.

## The C of every accepted program compiles

`ironc check` accepts a program and the C compiler refuses it: this was the
most frequent kind of bug here (#2454). The suites build each program the one
way they run it, so a program that is only checked, or whose `--debug` build
nobody tries, showed the bug to the first user who built it.

`tests/integration/accepted_c.py` takes every `.iron` file of `tests/` and
`examples/` that `ironc check` accepts and gives its C to clang with
`-fsyntax-only`, once as `ironc build` writes it and once as
`ironc build --debug` does. Nothing is linked or run. It is a step of the
`native-release` job of `ci.yml`, not a `ctest` row and not part of `quick`.
To run it, or a part of it, after a change of the emitter:

```sh
python3 tests/integration/accepted_c.py build/ironc . --jobs 4
python3 tests/integration/accepted_c.py build/ironc . --only conventional/accept
```

`tests/integration/accepted_c_known.txt` names the programs that fail today,
each with its open issue. The step fails on a failure that is not listed and
on a listed program that compiles: a fix removes its lines, and a new failure
is fixed, or filed and listed.

## No test asserts on wall-clock time

A test of the suite passes or fails by what the code under test does, never
by how fast the machine is (#1825). The owner's criterion: if the test
execution takes three times as long, nothing breaks. A test whose result
depends on the load of the machine either hides a real failure behind "it
was just load" or blocks a correct change.

The rule, for every test that CTest registers by default, every test of the
quick subset and every test a workflow runs:

1. **No assertion on an elapsed time, a ratio of times or a throughput.**
   Not "the wait returned within 400 ms", not "`--why` takes at most five
   times the calibration loop", not "the GPU is faster than the CPU". A
   lower bound on a wait that must not return early ("not before 50 ms of
   its 100") is fine: no load makes a wait shorter. A cost that must be
   held is counted in instructions, as a ratio of two runs of one binary,
   as `test_check_field_scaling` and `test_borrow_loop_paths_scaling` do: a
   count does not move with load, and a ratio does not move with the
   layout of the binary either. **No absolute instruction budget either.**
   A count moves by about 0.1% with where the linker put the compiler's
   data and with the path of the checkout, so a budget held to that margin
   passed on the hosted runner and failed in a work container for the same
   commit, and then failed on main itself (#2619, #2138). The budgets are
   performance checks run by hand, below.
2. **No ordering by `sleep`.** Two threads, or a test and a server, are
   ordered by something that waits for the other side: a channel, a latch,
   a join, the port being open, the line in the log, the response to a
   request sent after the one in question. A sleep may widen a window in
   which a bug would show; it may not be what makes the expected result
   come out.
3. **A time limit ends a hang and does nothing else.** It is at least ten
   times what the step usually takes, so that three times slower passes
   comfortably, and its failure says "hung" or "timed out", not a wrong
   result. For CTest's own `TIMEOUT`, `cmake/TestTimeouts.cmake` puts a
   floor of 900 seconds (`IRON_TEST_TIMEOUT_FLOOR`, times
   `IRON_TEST_TIMEOUT_SCALE`) under every test, so a test that takes up to
   90 seconds needs no `TIMEOUT` of its own; a longer one names at least
   ten times its usual time. Inside C tests the limit of a wait that must
   succeed is `TEST_IO_TIMEOUT_MS` (`tests/support/test_timeouts.h`), in the
   language server's pytest suite `REQUEST_TIMEOUT_SECONDS`
   (`tests/lsp/smoke/request_timeout.py`). A wait that is expected to time
   out keeps its own short value.
4. **A retry is not a fix.** `scripts/ci/ctest_with_retry.sh` runs the
   tests that failed a second time with fewer workers and names them
   ("second pass required by"); on GitHub Actions it also writes a warning
   annotation naming them, and the quick check's report does the same, so
   the second pass shows on the pull request without failing it (#2104).
   A test on that list that passes the second time depends on the load:
   file it and fix it by this rule. The load check below does not retry.

What holds it:

- `test_timeout_policy` (in the quick subset) reads the registered tests
  and fails when one has a limit under the floor, or when a performance
  check is registered by default or is in the quick subset.
- `test_clock_readers` (in the quick subset) fails when a source under
  `tests/` reads a clock and is not in `tests/ci/clock_readers.txt` with the
  number of lines that do. A test that starts to measure a time therefore
  changes that list in the same commit, where it is checked against this
  rule: the time may bound a hang, be a lower bound on a wait or be printed,
  and may not decide the result.
  It holds the sources that sleep the same way, in `tests/ci/sleepers.txt`:
  a sleep may pace a loop that polls for a condition and may be a lower
  bound on a wait; it may not put two threads in order, and it may not stand
  for "long enough" where the result changes when it was not. The other
  thread is waited for instead: a channel it sends on when it is there, a
  join, the end of a stream. A wait that is meant to end gets one generous
  limit (the network fixtures use 120 s); a wait that is meant to run out
  stays short, and the peer it waits for is held until the result is in.
- `scripts/ci/load_check.sh` runs the quick subset (`--full`: the whole
  suite) once as it is and then three times with every processor it runs
  on kept busy by three loops, without retries, and fails when a test fails
  under load. It prints the measured slowdown of each run and the tests
  that used more than half of their limit. Run it after adding a test that
  waits for anything, and before a release:

  ```sh
  scripts/ci/quick.sh && scripts/ci/load_check.sh           # the quick subset
  scripts/ci/load_check.sh --full --build-dir build         # the whole suite
  ```

  On a machine that others share, or one that moves busy loops away from
  the processors they were started on (the loops then slow nothing, and
  the factor it prints shows it), take processors away instead:
  `--restrict 1 --load-jobs 3` holds the runs under load to one processor
  with three workers and starts no loop. That slows what runs in parallel;
  a test that runs alone on one thread is not slowed, so the busy loops are
  the stronger check where they can be used.

- `scripts/ci/timeout_margin.py BUILD_DIR JUNIT.xml` names the tests of any
  run that took more than a tenth of their limit.

### Performance checks are run by hand and are not a gate

The tests that do assert on a time are performance checks. They are meant
to be run now and then, on an idle machine, and they are not part of the
default suite, of the quick subset or of any workflow; a failure of one
blocks nothing. They carry the CTest label `perf-manual` and are registered
only in a build configured with `-DIRON_PERF_TESTS=ON`. One command
configures such a build in `build-perf`, builds it and runs them one at a
time:

```sh
scripts/perf_manual.sh                # all of them
scripts/perf_manual.sh --list         # their names
scripts/perf_manual.sh -- -R '^test_borrow_why_time$'
```

| Test | What it limits |
|---|---|
| `test_borrow_why_time` | `iron check --why` and `iron.borrowWhy` against work timed in the same rounds (#1154) |
| `perf_borrow_cost` | the borrow pass: milliseconds per function, share of the check, warm and cold against uncached (#959) |
| `perf_check_cost` | `ironc check` in milliseconds per declared function (#1165, #1182) |
| `perf_borrow_scale` | three seconds for each program shaped to cost more than its size |
| `perf_http_keep_alive_latency` | 15 ms a request on a persistent connection (#520) |
| `perf_lsp_parent_death`, `perf_parent_death_detection` | `ironls` exits within two seconds of its input closing, five of its parent dying |
| `perf_ml_gpu` | a matmul is faster on the GPU than on the CPU (needs CUDA) |
| `perf_windows_broker_rate` | 50,000 callbacks a second from the stand-in library to the Iron client (needs Wine) |
| `reflection_hash_benchmark` | the derived hash at most twice as slow as the hand-written one |
| `benchmark_smoke`, `benchmark_full` (`--full`), `benchmark_process_regressions` | Iron against C per benchmark problem, and the harness that times them |
| `perf_test_runtime_deadline`, `perf_test_runtime_elastic_pool`, `perf_test_stdlib_net_dns`, `perf_test_stdlib_net_udp`, `perf_test_stdlib_net_tcp` | a timed wait returns no later than a few hundred milliseconds after its time |
| `test_diagnostic_budget` | `ironc check` of a file with 512 undefined names in at most 150 million instructions (#1421, #2619) |
| `test_ml_check_budget` | `ironc check` of twelve `import ml` programs, each within its budget in million instructions (#1250, #2138) |
| `lsp_edit_budget` | the instructions of one edit in the language server, for an `import ml` document and one importing several modules (#1284, #2619) |

The last three count instructions under callgrind instead of timing, and
need valgrind (they are skipped without it). Until 2026-12-24 they were
in the default suite, and `test_diagnostic_budget` in the quick subset as
well: an absolute count moves by about 0.1% with the layout of the
binary and the path of the checkout, and `test_diagnostic_budget` passed on
the hosted runner while it failed in work containers for the same commit,
then failed on main itself (#2619); `test_ml_check_budget` had failed on
main since 2026-12-18 (#2138). What they measured on main at 20293f53
(2026-12-24, Linux x86-64, default build type, millions of instructions;
over the budget in bold):

| Test | Program | Budget | Main at 20293f53 |
|---|---|---|---|
| `test_diagnostic_budget` | 512 undefined names | 150 | **150.25** (150,253,971 and 150,271,536 in two runs) |
| `test_ml_check_budget` | `check_only.iron` | 300 | 137 |
| | `one_layer.iron` | 297 | 273 |
| | `one_optimizer.iron` | 326 | 312 |
| | `one_loader.iron` | 300 | 231 |
| | `one_function.iron` | 300 | 172 |
| | `frontend/autograd.iron` | 300 | 204 |
| | `frontend/serialize.iron` | 300 | 199 |
| | `frontend/nn.iron` | 442 | **515** |
| | `frontend/layers.iron` | 500 | **573** |
| | `frontend/optim.iron` | 480 | **686** |
| | `frontend/data.iron` | 300 | **383** |
| | `frontend/function.iron` | 300 | 262 |
| `lsp_edit_budget` | `check_only.iron`, per edit | 300 | 136 |
| | `edit_budget_modules.iron`, per edit | 450 | 284 |

The budgets are left where they were: the five programs over them are the
open cost work of #2138 and #2619, not a new limit. Run one by name:
`scripts/perf_manual.sh -- -R '^test_ml_check_budget$'`.

A script that has both kinds of check keeps its time limits behind
`IRON_PERF_ASSERT=1`, which these tests set: without it the same script
runs in the suite and checks only what does not depend on the machine
(`test_borrow_why_lsp`, `test_borrow_cost`, `test_check_cost`,
`test_borrow_scale`, `reflection_hash_matches_manual`). A new test that
measures a time goes here, through `iron_perf_manual_test()` in
its `.test.cmake` file (`cmake/TestFiles.cmake`), and nowhere else.

The latency and memory-growth measurements of the language server
(`tests/lsp/slos`, `tests/lsp/soak`) and the Benchmark and build-time
workflows are outside CTest and were already informational.

## Require the Wine tests in the Linux pre-merge image

`test_windows_broker_standin` and `test_windows_callbacks` build an Iron
program for `windows-x86_64` and run it under Wine against a foreign DLL.
The program links a Windows runtime bundle, which must be compiled from
the checkout: a change to the runtime is what can break a foreign
callback. The [pre-merge image](../../scripts/ci/premerge/Containerfile)
sets `IRON_WINSDK` and `IRON_WINDOWS_BUILTINS`, so the tests use
`scripts/rt/build_windows_bundle.sh` to build that bundle from source.
It sets `IRON_WINDOWS_TESTS_REQUIRED=1` so a missing prerequisite fails
the suite. The two tests are part of the ordinary Linux CTest run.

Build this private image from the repository root with the Linux x86-64
suite image as its base. The base must have Wine (both `wine` and
`wineserver`), MinGW-w64 and the build tools. The build runs a Windows
program under Wine and fails if it cannot. Use the resulting image for
the pre-merge suite. Rebuild it when the pins change. The SDK and CRT
licence acceptance in #1797 applies to this project's CI only. Keep the
image and build cache private.

```sh
podman build -f scripts/ci/premerge/Containerfile --build-arg BASE_IMAGE="$base" -t iron-premerge .
```

To check the gate alone in that image after building Iron, run
`ctest --test-dir build --no-tests=error -V -R '^test_windows_(runtime_on_linux|broker_standin|callbacks)$'`.
Check that all three tests passed.

Where there is no SDK (GitHub's hosted runners, a developer's machine) the tests use the development release's bundle when
the checkout's runtime sources are the ones it was built from, and are
skipped otherwise. Three things differ between the bundle built on Linux
and the published one, built on Windows; the header of
`scripts/rt/build_windows_bundle.sh` lists them. The one that limits what
Wine tests can cover is that the Linux-built bundle has no OpenSSL, so a
program that imports `http`, `websocket`, `crypto` or `mysql` does not
link against it.

The SDK and CRT are Microsoft's. They are fetched by
`scripts/toolchain/install_winsdk.sh` at the versions pinned in
`src/cli/toolchain_pins.h`, stay on the machine that fetched them, and
are never committed, attached to a release or put in a bundle
(`scripts/rt/winsdk.py check`). `test_windows_runtime_on_linux` covers the
helper, the pins and, on a machine with the SDK, that it is the pinned one.

The hosted Windows job (`build-and-test-windows`) also runs
`test_windows_broker_standin`, natively against the runtime it builds
from the checkout (#2449). `test_windows_adapter_imports` checks its lists
everywhere and is reported Skipped where there is neither Windows nor Wine
to run its probe. `test_windows_import_homes` checks that each function the
runtime imports comes from the DLL it belongs to, and that Wine's DLL of that
name exports it (#1813). To check a published bundle by hand, unpack it and
run `python3 tests/windows/import_homes.py build/ironc --bundle DIR`.

## Required status checks

The `main` ruleset requires one check, the only one a pull request
reports:

| Workflow | Required checks |
|---|---|
| Quick | `quick` |

The other test workflows (CI, Release's build matrix, `parity`,
`v4-acceptance`, `tsan` and the rest) run in Full CI. Review a failing run
of any of them before a release.

Performance is measured after a release is published, or by hand: the
Benchmark, SLO and build-time workflows. They are informational: the release
binaries do not wait on them, and a slow result or an unavailable runner never
fails the release.

## Configuration walkthrough (GitHub UI)

1. **Repository → Settings → Branches**.
2. Under **Branch protection rules**, click **Edit** next to `main` (or
   **Add branch protection rule** if missing; pattern `main`).
3. Check **Require a pull request before merging**.
   - Sub-check: **Require approvals** ≥ 1 (v1 baseline).
   - Sub-check: **Dismiss stale pull request approvals when new commits are pushed**.
4. Check **Require status checks to pass before merging**.
   - Sub-check: **Require branches to be up to date before merging**.
   - In the search box, add the name from the table above. Copy it
     verbatim — spelling must match exactly.
5. Check **Require conversation resolution before merging**.
6. Check **Require signed commits** (optional v1; recommended v1.x).
7. **Do not allow bypassing the above settings** — **MUST be checked**.
   This removes the administrator override that would otherwise let a
   repository admin click "merge anyway" on a red check. Administrators
   are not excluded from the Core-Value gate. See Threat T-07-08-03.
8. **Allow force pushes**: **never** on `main`.
9. **Allow deletions**: **never** on `main`.
10. Click **Save changes**.

## Zero-bypass policy

No one — including administrators — merges a PR with a red `parity` check.
No `--no-verify`, no admin override, no "I'll fix it in a follow-up PR",
no "the test is flaky" (fix the flake, then merge).

If `parity` fires and you believe it is a false positive:

1. Download the `parity-output` artifact attached to the failed run.
2. Reproduce locally: `cmake --build build -j && ctest --test-dir build -R 'test_parity_ironc_lsp(_fmt)?$' --output-on-failure`.
3. If the local reproduction passes but CI fails, open an issue tagged
   `parity-flake` with both logs attached. Do not merge.
4. If the local reproduction also fails, you have a real divergence.
   Fix the divergence in the same PR. This is non-negotiable per D-11.

## Drift monitoring

`tests/lsp/invariant/test_phase7_audit.sh` runs as a ctest invariant on
every PR, in the quick subset (label `phase-m6-invariant`). It verifies:

- `.github/workflows/parity.yml` still exists and is a regular file.
- Every Phase 7 artifact from D-14 (supervisor.c, crash_dump.c, rss.c,
  soak harness, tsan driver, slos measurement, fuzz harnesses, notarize
  script, version.c, this file, etc.) still exists.
- Every `phase-m{1..6}-invariant` CTest label is populated.
- `test_parity_ironc_lsp` and `test_parity_ironc_lsp_fmt` are both
  registered under `phase-m6-invariant` (dual-labelled alongside their
  original labels).

If somebody deletes `parity.yml` in a PR, `test_phase7_audit` fires red
and the PR cannot merge.

## Adding a new required check

1. Land the new workflow on `main` as **not-required**. Let it run on
   5-10 real PRs.
2. If it stays green and useful, update the table above in this file
   with a new row.
3. Only after this file is updated, add the check name to the GitHub UI
   required-checks list.

This ordering guarantees the UI state is always a subset of, or equal
to, what this file documents.

## Removing a required check

1. Open a PR that edits this file to delete the row **and** explains why
   (outdated coverage, replaced by a stronger check, etc.).
2. Merge the documentation PR.
3. Only then remove from the GitHub UI.

Never remove a required check ahead of the documentation PR.

## Related documents

- `docs/dev/release-runbook.md` — the v1.2.0-alpha.7 tag-cut procedure
  depends on branch protection being configured per this file.
- `docs/dev/publisher-namespace-checklist.md` — VSCode Marketplace + Zed
  Registry publish is human-gated, outside CI.
- `docs/dev/apple-notarization-setup.md` — 5 GitHub secrets that
  `release.yml` consumes when tagged.
- `.planning/phases/07-m6-production-hardening/07-CONTEXT.md` §D-11 —
  the rationale behind promoting parity to a blocking gate.
- `docs/dev/PHASE-36-BRANCH-PROTECTION-PLAYBOOK.md` — Phase 36
  maintainer playbook for applying the refreshed protection.
