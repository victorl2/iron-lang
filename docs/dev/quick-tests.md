# The quick subset: what every pull request runs before it merges

The full suite takes most of an hour, and pull requests merge without
running it: the full CI runs by hand and before every release
([ci-gates.md](ci-gates.md)). In exchange one thing always runs: a subset
of the suite held to five minutes by its record (#1730). It is the CTest label `quick`, and one script runs it:

```sh
scripts/ci/quick.sh
```

The script configures `build-quick` (or `--build-dir DIR`), builds only the
programs the subset runs, runs it with eight workers, prints the time and
the slowest tests and how the run compares with its record, and fails
when a test fails or when the tests that ran took more than twice their
recorded time adjusted for machine speed (#2509). A run over five minutes warns and does
not fail. `--list` prints the tests; `ctest --test-dir <build> -L
quick` runs them in a build directory that is already built.

## The rule

A pull request merges only after `quick` passed on the exact commit being
merged:

1. locally, with `scripts/ci/quick.sh`, after the last rebase on
   `origin/main`; and
2. in the pull request's `quick` check, on that same commit.

A push or a rebase after a pass means running it again: the pass belongs to
the commit, not to the branch. `quick` is the only CI a pull request runs.
Before pushing, run the tests of what the change touches as well, on your
own machine; a test workflow can also be started by hand on the branch
([ci-gates.md](ci-gates.md)).

When `quick` fails, the pull request does not merge. A test that fails on
unchanged main as well is a bug of main: file it and fix it first, do not
merge around it. Exit status 3 means every test passed and the tests that
ran took more than twice their adjusted record. Check which tests grew as
described below.

## What is in it

`tests/quick/tests.txt` is the list, one test name per line, grouped by
area. `cmake/QuickTests.cmake` adds the label `quick` to each of them, on
top of the labels they have. A name that is not a registered test stops the
configure step of `scripts/ci/quick.sh` on Linux (it configures with
`-DIRON_QUICK_STRICT=ON`). Other configurations register fewer tests (the
sanitizer builds, a build without pytest-lsp or with `IRON_BUILD_LSP=OFF`)
and only print the names they passed over (#1789).

The script builds the programs that the tests of the list name in their
commands and environments, and `ironc`, `iron` and `ironls`. A test whose
script needs another build product that it does not name (as
`test_json_rounding` needs a library of its directory) fails in a build
directory that `quick.sh` made; name the product in the test's command
before adding such a test.

The subset is chosen for what it covers per second:

- the unit tests of the lexer, parser, resolver, type checker and analyzer,
  of the borrow rule and the thread rule, of HIR, LIR and code generation,
  of the runtime and of the language server;
- the programs that must be rejected: the whole compile-fail corpus
  (`test_compile_fail`), the negative acceptance corpus
  (`test_v4_acceptance_fail`) and the tests of the wording and position of
  diagnostics;
- run fixtures: the ones registered one by one for every section of the
  language definition, and a sample of the build-and-run corpus
  (`test_quick_fixtures_1` to `_4`): the first fixture of every directory
  of `tests/integration/v4` and every fourth after it
  (`IRON_QUICK_SAMPLE` in `tests/quick/CMakeLists.txt`), and the fixtures pinned
  in `tests/quick/fixtures.txt`, one or two programs for each list layout
  of the manual: `[T]`, `[T, layout: soa]`, `[I]`, `[I, unordered]`,
  fixed arrays and bounded vectors;
- one program through each path of the compiler
  (`test_quick_backend_paths`): `check`, `build`, `build --release`,
  `build --no-optimize` and `run`;
- the language server smoke (`lsp_smoke` and the short `lsp_*` runs), the
  formatter and the CLI/LSP parity tests;
- the leak programs in their short form (`test_leak_programs_quick`,
  [leak-programs.md](leak-programs.md)): the runner's self-test and six
  generated programs, by drop counts and resident memory, without valgrind;
- the import and visibility tests of the standard library
  (`test_stdlib_imports`, `test_stdlib_private`, `test_enum_visibility`,
  `test_reflection_visibility`), library stubs, packages and the command
  line;
- the part of the Windows job that costs seconds (`test_fixture_tmp_paths`,
  `test_node_import_paths`; see below).

No absolute instruction budget is in it. `test_diagnostic_budget` was, and
on 2026-12-24 main itself was over its 150 million instructions by the
length of the checkout's path and the layout of the binary (#2619), so the
subset failed locally for every change. It and the other budgets are
performance checks run by hand now ([ci-gates.md](ci-gates.md)). A ratio of
two counts of one binary, as `test_check_field_scaling` takes, does not
move that way and stays.

## What the subset knows about Windows

The subset runs on Linux. On 2026-12-14 four pull requests passed it and
left main red (#1904), two of them for Windows alone: #1864 gave a unit
test a pthread condition variable, which the pthread shim the tests use on
Windows does not have, so the Windows job could not build the test
programs; and #1901 made file operations return a `Result`, which showed
that two run fixtures had always failed to write under `/tmp` on Windows.
The Windows job takes most of an hour and nobody waits for it.

Four tests find these kinds on Linux. The last two are in the
subset. `test_windows_syntax` was, until 2026-12-29: it takes all four processors for 40
to 57 s, and the full suite runs it before anything is merged (#3775). Run it
yourself after a change to C code that Windows builds.

- `test_portable_c` (`tests/unit/portable_c.py`, in the full suite) refuses
  `sprintf`, which stops the macOS build, and `small` or `hyper` as a name in
  a file that includes the Windows SDK, whose headers define them.
- `test_windows_syntax` (`scripts/ci/windows_syntax.py`) configures the
  tree for Windows with the MinGW-w64 cross compiler, which makes CMake
  take every `if(WIN32)` branch, and runs the compile command of every C
  file of the Windows build with `-fsyntax-only`: about 500 files, nothing
  built. It is skipped
  without the cross compiler (`apt install mingw-w64`), and a skipped
  test checks nothing: read the skipped lines of the report.
  `IRON_REQUIRE_WINDOWS_SYNTAX=1` makes a missing compiler a failure.
  MinGW-w64 is not
  the Windows SDK the real build uses, and `src/util/os.h` leaves three
  declarations to MinGW-w64 that it makes itself for the SDK. Two kinds of
  difference the test finds for itself.
  The first is a keyword: the keywords of a compiler
  extension (`__int64`, `__ptr64`, `_inline`, `__forceinline` and their
  like) are macros in MinGW-w64 or accepted by its gcc, and the Windows
  compiler refuses them under `-Wpedantic -Werror` (#2250 stopped the
  Windows build of main with one cast). A second pass runs the pinned
  clang for the Windows target as a preprocessor over every compile
  command, with the MinGW-w64 headers, and fails on each such keyword
  clang reports in a file of the repository; it first checks on probe
  files that it still reports each keyword MinGW-w64 hides, and fails if
  it does not. It looks at extension keywords only: any other warning of
  the real build is still found by the Windows job alone.
  The second is a header or a name of the C library that MinGW-w64 has and
  the SDK does not. `#include <strings.h>` and two calls of `strncasecmp`
  passed this test and stopped the Windows build of main, and with it every
  development release, for two days (#3054). A third pass compiles the
  repository's C files again with those headers and names taken away
  (`scripts/ci/mingw_only_names.txt`), after checking on probe files that it
  reports them. The list was measured against the real SDK;
  `scripts/ci/mingw_only_names.py` says how to write it again. When the
  pass names something, use what `src/util/os.h` provides or standard C.
- `test_fixture_tmp_paths` fails when a run fixture that Windows runs
  names a path under `/tmp`.
- `test_node_import_paths` (`tests/ci/test_node_import_paths.py`) fails
  when a tracked JavaScript or TypeScript file gives a dynamic `import()`
  anything but a string literal or `pathToFileURL(...)`. Node reads the
  argument as a URL and refuses a Windows path (`C:\...` has the scheme
  `c:`); `editors/vscode/test/vsix.test.mjs` did that, passed on Linux and
  stopped the development release in the Windows release job (#2170).

What the subset still cannot find: a name outside the C library headers
that MinGW-w64 has and the SDK lacks, a Windows failure at link or run time
(the third fixture of #1904 failed because Windows reports a directory
opened as a file as a permission error), a test that fails only under a
sanitizer, a failure that needs another job on the same machine (a
fixed port taken by a parallel job), and any other Windows failure of the
Node tests of the editor extension: they run on Windows only in the
`build-windows` job of the release workflow, after the merge (`npm run
package`). Those are the full CI's, or the release's.

## What the subset knows about macOS

The macOS job runs in Full CI only. On 2026-12-17 it stopped the release
with five tests that passed everywhere else (#2243), none of them a
failure of the compiler or the library on macOS: each was a test written
on Linux that took something Linux does for granted.

- `paste -sd' '` with no file. GNU paste reads its input; BSD paste prints
  its usage and nothing else. `test_match_value` runs with `set -e` and
  failed. Nine other tests built both sides of a comparison that way,
  compared an empty text with an empty text and had passed on macOS since
  they were written. `test_shell_portability`
  (`tests/ci/test_shell_portability.py`, in the subset) reads every tracked
  `.sh` file and fails on `paste` with no file, `sed -i` with no suffix and
  `grep -P`; the scripts that compare two texts now fail when the expected
  one is empty.
- A connection that `accept` refused at the descriptor limit stays in the
  listen queue on Linux and is closed on macOS. The poller reports the
  refusal the same way on both; the test that then waited for "the same
  client" dials again on macOS.
- A TCP connection on the loopback interface that refuses a byte is full
  for good on Linux, where `send` delivers before it returns, and takes
  more a moment later on macOS. A test that needs a socket that takes no
  more uses a pair of connected local sockets (`socketpair`), where that
  holds on both.
- `/proc/self/statm`. The leak programs read their resident memory there;
  on macOS they ask the runner ([leak-programs.md](leak-programs.md)), and
  `test_leak_rss_asked` takes that way on Linux.

What the subset still cannot find: anything else that differs between the
two systems. A test that depends on how the kernel behaves (sockets,
descriptors, signals, the file system) is run in Full CI before it is
called done.

Left out: fuzzers, sanitizer and valgrind runs, the leak check (the valgrind
runs of the corpus and of the leak programs), soak, the
ml library, the optimizer and elision parity oracles, the whole-corpus
borrow runs, anything that needs the network (the `npm install` of the
grammar tests), any test over about ten seconds unless nothing else
covers its area. A test that passes or fails by a wall-clock time is in
no suite at all (#1825, [ci-gates.md](ci-gates.md), "No test asserts on
wall-clock time"): `test_borrow_why_time` was in the subset and failed one
of four runs on the hosted runner, twice in that run, with `--why` at 5.4
times its calibration against a limit of 5 (#1794). It is now a
performance check run by hand (`scripts/perf_manual.sh`), and what it
checked besides the time is `test_borrow_why_lsp`. `scripts/ci/load_check.sh`
runs the subset with every processor kept busy and fails when a test fails
for it.

## A skipped test is not a failed one

A test that cannot check anything where it runs says so and is skipped
(exit status 77 under `SKIP_RETURN_CODE`, as `test_check_field_scaling`
does without valgrind). `quick.sh` does not count it as failed (#1792). Its
report says how many tests were skipped and gives each with its reason, the
line of its output that says `SKIP`, or `SKIP_RETURN_CODE=77` when it
printed none:

```
quick: skipped 1 of 669, which checked nothing here:
quick:   test_check_field_scaling: check_field_scaling SKIP: no valgrind
```

A test that was not run for any other reason (its program is not built, it
is missing from the run) is a failure, as before. A run that skipped a test
is not recorded by `--record`: the time of that test was not measured. Read
the skipped lines of a passing run: a test skipped on the hosted runner
checks nothing there, and the pull request check installs valgrind so that
it runs.

## The file list comes first

Before it builds anything, `scripts/ci/quick.sh` reads what the branch
changes against `origin/main` (`scripts/ci/undo_check.py`, #1778) and
prints the number of files and every file the branch deletes. It fails,
with exit status 1, when the branch takes back what main merged in the 40
commits before the one the branch stands on:

- a file is put back to what it was before one of those commits, or is
  deleted again after one of them added it; or
- every line one of those commits added to a file (three or more) is
  removed.

This is what a tree built on an older main and committed on top of the new
one looks like. It happened once: #1767 was written on a main that was two
pull requests behind, its tree was then given the newest main as parent
without a rebase, and its diff deleted #1761 and #1762 an hour after they
merged. The commands that do this are `git reset --soft origin/main`
followed by a commit, `git commit-tree`, a merge with `-s ours`, and
copying a work tree over a fresh checkout. A branch is brought up to date
with `git fetch origin && git rebase origin/main`, or by merging
`origin/main` into it, and with nothing else.

A change that means to remove what was merged a short while ago (a revert,
a test file committed by mistake, tests of a spelling that is removed) says
so in a commit message of the branch, one path or shell pattern per line:

```
Undoes: tests/integration/v4-fail/regressions/simd_alias_*
```

Run over the 40 commits of main up to #1777, each against its parent, the
check refuses #1767 (26 files of #1761 and #1762) and three others: #1701
and #1748, which delete files on purpose and would carry the line, and
#1664, which rewrote all nine lines #1638 had added to one file. The other
36 pass.

What it does not see: a branch that reverts part of what a commit added to
a file and keeps the rest, and anything older than the 40 commits. Read
`gh pr diff <n> --name-only` before merging all the same: every file in it
is one the change meant to touch.

`QUICK_BASE` names another base than `origin/main`. When the base is not a
commit of the clone the script says that the check was not run and goes
on; with `QUICK_REQUIRE_BASE=1`, which the pull request check sets, that is
an error. `tests/quick/test_undo_check.py` (`test_undo_check`, in the
subset) holds the check to this on repositories it builds.

## The limit and its guard

The limit is five minutes for the run of the subset on a GitHub-hosted
Linux runner, with its four workers. It is the
owner's decision; nothing in the repository raises it. The record holds
it, not the clock of the run being checked: the speed of a hosted runner
is not a property of the change (#2104, operator's decision of
2026-12-16).

What holds it:

- `tests/quick/times.txt` is the recorded run of the subset: the wall time
  with four workers and the seconds of every test. `test_quick_budget`,
  itself in the subset and in the full suite, fails when the recorded wall
  time is over 300 seconds, when the recorded tests add up to more than
  1200 seconds (what the four processors of a hosted runner get through in
  five minutes), or when the record is not a record of the subset as it
  is: a test in the list with no recorded time, a recorded test that is no
  longer in the list, numbers that are not one run's. It reads no clock.
- So a test cannot be added to the subset without recording it again, and
  the record cannot be over the limit.
- The report gives the sum of test times, the sum recorded for the same
  tests, their ratio, the median factor and the adjusted ratio. A test
  that was skipped, needed a second pass or has no recorded time is
  left out of both sums and the median. The report counts these tests.
- For each compared test, divide its time by its recorded time. The
  median of those factors estimates the effect of the machine and its
  load (#2509). A time rounded to zero on either side contributes to the
  sums only. With no usable factors the median defaults to one.
- Multiply the recorded sum by that median. Exit status 3 means every
  test passed but the measured sum exceeded twice this adjusted sum.
  For five tests recorded at one second each, a run of three seconds
  each passes. If the fifth takes 19 seconds, the sum is 31 seconds,
  above twice the adjusted 15 seconds. The same rule catches a growing
  test on a faster machine. A uniform slowdown is invisible to this
  comparison. Use the instruction counts to investigate compiler cost.
  The factor of two stays fixed. Recording a new run skips the comparison.
- A run whose tests took longer than 300 seconds (`QUICK_LIMIT_SECONDS`)
  is reported and warned about, and does not fail.
- The 15-minute job limit in `.github/workflows/quick.yml` covers
  dependency installation, compilation and tests.
- On GitHub Actions the report also writes annotations to the pull
  request: a warning for a run over five minutes, a warning naming the
  tests that needed a second pass, and an error for a run over twice the
  adjusted record. `scripts/ci/ctest_with_retry.sh` writes the same second-pass
  warning in the jobs that call it directly. None of the warnings fails
  the job.

What the decision accepted: a test that became slower without failing is
seen at the next `--record`, or in the check when the run as a whole
doubles; the check does not see it before.

The record is taken where the check runs, on a hosted runner (#3775). A
record of another machine compares two machines. Push the branch, then
start the workflow by hand and take the file it uploads:

```sh
gh workflow run quick.yml --ref BRANCH -f record=true
gh run download RUN -n quick-times -D tests/quick
```

It runs `IRON_TEST_NO_RESULT_CACHE=1 scripts/ci/quick.sh --jobs 4 --record`,
which runs every fixture. A run in which a test needed a second pass is
not recorded, and neither is one over the limit; the file it uploads is
then the old one or one that `test_quick_budget` refuses.

Record after any change of the list, and when the corpus has grown by about
a tenth: the record does not see a test that became longer because it has
more fixtures. Take three recordings. Hosted runners differ by about 1.6
times in speed; the time of the build step tells them apart (about 50 s, 75 s
and 110 s on 2026-12-29).
Commit the one with the median sum of tests. When the median is over the
limit, make the subset smaller; do not pick a faster runner's record.

| run on 2026-12-29, 685 tests | build | tests | test-seconds |
|---|---|---|---|
| 52511555367 | 50 s | 219.0 s | 663.8 |
| 52511567830, the record | 75 s | 293.0 s | 915.0 |
| 52511542584, refused: over 300 s | 111 s | 348.8 s | 1095.2 |

Six recordings on the same day with a larger subset (one fixture in three, or
with `test_windows_syntax` and `lsp_stdlib_visibility`) had medians of 318 and
358 s and were not used. A test that takes several processors costs more than
its own time: `test_windows_syntax` took all four, so 52 s of it were 52 s of
the run. The record is 7 s under the limit on a runner of middle speed: the
next growth of the corpus needs a smaller subset.

When the subset is over the limit, or close to it, take tests out of
`tests/quick/tests.txt` or raise `IRON_QUICK_SAMPLE`; do not raise the limit.
The corpus grows by hundreds of fixtures a month, and the sample grows
with it: that is the first place to look. If a run exceeds twice its adjusted
record, look for tests that grew relative to the other tests. Repeat the
run unchanged if the slowdown appears transient.

## Unchanged tests are skipped

The fixture runs of the subset use the record of passes of
[test-result-cache.md](test-result-cache.md): a fixture whose generated C
and other inputs are the same as when it last passed is not built or run
again. The quick sample and the acceptance shards of the full suite share
their records, so a fixture that passed in one is skipped in the other.
`IRON_TEST_NO_RESULT_CACHE=1` runs everything.
The report of `quick.sh` says how many fixtures were left out this way; it
reads the counts the runners end their output with from the JUnit file,
where `quick.sh` has CTest keep the output of passing tests whole.

## What it catches

Measured on 2026-12-13 against the last 40 merged pull requests that fixed
a bug in the compiler, runtime, standard library or language server (#1580
to #1744). For each, `scripts/ci/quick_evidence.sh` built the merge commit
with `src/` put back to its parent, so the bug was back and the fix's own
regression tests were there, ran the subset, and ran what failed again on
the merge commit itself.

| | pull requests |
|---|---|
| a test of the subset fails without the fix and passes with it | 35 |
| a unit test of the subset does not compile without the fix | 2 |
| every test of the subset passes without the fix | 3 |

So the subset would have stopped 37 of the 40. Of the 35: the sample of
run fixtures alone caught 11, the compile-fail and negative corpora 10,
the visibility, stub, capability and check scripts 13, the CLI/LSP parity
test 1. The two that do not compile are `test_borrow_stub` (#1664) and
`test_hir_to_lir` (#1618).

How it was run: the tests at each commit were a superset of the subset
(every candidate under a minute and the eight acceptance shards), so that
subsets could be compared; which of the failed fixtures the sample holds
was then worked out from the sample's rule and the corpus of that commit.
The subset as committed was not itself run 40 times.

The three it misses, and the kinds they stand for:

- a wrong program that only its one run fixture shows, when that fixture is
  not in the sample (#1680: one fixture, at an odd position). The sample
  held every second fixture then; the whole corpus would have caught this
  one too, for about twice the fixture time;
- a data race (#1583): the unit test passes without the fix unless it runs
  under ThreadSanitizer, which the subset leaves out;
- a program wrongly rejected whose regression test is in the corpus of
  accepted programs of the borrow rule (#1580): only the whole-corpus
  borrow run (`test_borrow_corpus`, over a minute) checks it.

The share depends on the sample: with every fourth fixture, as now, it was 34
of 40, with the whole corpus 38 of 40. This measures whether a bug of the kind
that was fixed would be seen if it came back, since the tests that show it
were written with the fix; a new bug that no test describes yet is caught
by neither the subset nor the full suite.

Time, on the development machine (24 processors, shared with other work,
load average 10 to 15 during the measurements), `ctest` only:

| run | wall time | test-seconds |
|---|---|---|
| new commit: no record of passes, the C object cache cold | 40.8 s | 288 |
| no record of passes, the C object cache warm | 34.6 s | 231 |
| unchanged tree, record of passes warm (352 of 617 sampled fixtures skipped) | 30.0 s | 195 |
| four processors and four workers (`taskset -c 0-3`, `--jobs 4`), no record of passes | 99.8 s | 379 |

The record in `tests/quick/times.txt` was taken again on 2026-12-14, when
`test_undo_check` joined the list (#1778), on another machine (16
processors): 671 tests, 52.6 s, 282 test-seconds; and once more the same
day when `test_borrow_why_time` left it (#1792), on a machine of 24
processors that was not idle (load average 20): 670 tests, 74.6 s, 547
test-seconds.

Building what the subset needs from an empty build directory took 32 s
with eight workers.

On the GitHub-hosted runner (`ubuntu-latest`, four processors, `--jobs 4`),
the pull request check of #1791 on 2026-12-14:

| run | build | tests | test-seconds | whole job |
|---|---|---|---|---|
| 49203042460, passed: no record of passes to restore | 51 s | 154.5 s | 555 | 4 min 36 s |
| 49203658067, failed on `test_borrow_why_time` (#1794): record of the run above | 54 s | 140.6 s | 484 | 4 min 12 s |
| 49204454485, passed, 670 tests: record of the first run | 73 s | 196.2 s | 719 | 5 min 28 s |
| 49205743857, passed, 670 tests: record of the run above | 72 s | 187.0 s | 675 | 4 min 56 s |
| 49206472471, passed, 670 tests, the commit that merged: record of the run above, 0 of 2087 fixtures left out | 85 s | 213.6 s | 779 | 5 min 34 s |

The last three passed in a row, and #1791 merged on the last. The slowest
of them used 214 of the 300 seconds: the hosted runner leaves less room
under the limit than the development machine does, and the sample grows
with the corpus. Each of the
last two restored the record of passes the run before it had saved, and it
saved nothing:

```
quick: 0 of 2087 fixtures were unchanged since they last passed and were not run
```

(the fixtures of every runner of the subset: the sample and the tests
registered one by one; the report prints this line since #1792). On the
development machine the same line read 366 of 2087 for a run after a run
with every fixture. A record names the C compiler by the inode of its
binary and the host by its kernel and processor
([test-result-cache.md](test-result-cache.md)), and every hosted job is a
new machine; which of these differs has not been measured (#1798). So on
the hosted runner the check takes what a run without a record takes: 155
to 214 s of tests so far, by the machine the job lands on (the same 269
targets built in 51 s on one and 85 s on another). The four fixture shards
took 36 to 39 s each in the run that failed, 55 to 58 s in the one before
it and 70 to 86 s in the three after it; with no count printed then, that
run cannot be told from a faster machine. A run that fails saves no
record.

Between 2026-12-18 14:03 and 2026-12-19 09:02 UTC, the 110 newest runs of
the check: 95 attempts in which every test passed (687 tests each, none
skipped or retried, 0 fixtures left out by the record of passes). Their
tests ran 215.3 to 403.3 s (median 291.3) and added up to 655.7 to 1233.2
test-seconds (median 914.6). 45 of the 95 failed on the 300 s rule of the
time, with every test passing; that is what #2104 removed. Against the
record of 794.7 test-seconds the same runs are 0.83 to 1.55 times the
record (median 1.15, nine over 1.5), so none fails the rule that replaced
it. A run of the subset on a busy development container (load average
about 60 on 24 threads) took 1497.0 test-seconds, 1.88 times the record.
How far the record itself moves with the machine that takes it is #2509.

## The pull request check

The job `quick` of `.github/workflows/quick.yml` runs `scripts/ci/quick.sh`
on a GitHub-hosted Linux runner for every pull request, with a job limit of
15 minutes. It has its own concurrency group, so only a newer push to
the same pull request cancels it. It keeps no
record of passes between runs since #3776: hosted runners differ in
processor and kernel, which are in the key, so it skipped fixtures in 1 of
75 runs (#1798). It
checks out the history of the pull request and of `origin/main`
(`fetch-depth: 0`) and sets `QUICK_REQUIRE_BASE=1`, so that the file-list
check runs and is not skipped.
