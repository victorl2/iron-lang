# Skipping a test that is unchanged since it last passed

Most changes to the compiler do not change the C generated for most tests.
A test that builds a program and judges its run gives the same result as
long as the binary and the judging are the same, so the runners record each
pass and skip a test whose inputs all match a recorded pass (#1560). A
failure is never recorded: a failing test always runs.

Nothing is committed to the repository. The records are a local cache next
to the C object cache, `~/.iron/cache/test-results` (`$IRON_CACHE_DIR/test-results`,
or `$IRON_TEST_RESULT_DIR`).

## What a record covers

A record is the file `<root>/<inputs digest>/<build key>.pass`.

**The build key** comes from `ironc build` and names everything the binary
is made from (`src/cli/cc_cache.h`, "Build key"):

- the generated C of the program, by content (the standard library code
  lowered into it is part of it), and of each unit when it is cut into
  units (`src/cli/c_units.h`), so a cut program has another key than the
  same program in one file;
- every C source of the runtime and standard library the build compiles,
  and every header any of them reads, system headers included, by content;
- the C compiler (path, toolchain version, size, modification time and
  inode of the binary), the host, and every argument of the compile and
  link command in order: `--target-cpu`, `--debug`, `--no-optimize` and
  `--release` (these two through the generated C), sanitizer flags from `IRON_CFLAGS`, defines, include
  paths, libraries;
- the environment variables clang and the linker read;
- every object, archive, library or other file the command names, alone
  or inside a flag (`-fsanitize-ignorelist=FILE`), and every `-l` library
  found in one of its `-L` directories (by content up to 32 MB, by size
  and modification time above). A library of the system (`-lm`, `-lssl`)
  is in the key by name only; the host part of the inputs digest stands
  for it, and a program that links OpenSSL is never skipped (below). The
  ml bridge is linked by file; LibTorch itself is loaded at run time from
  the backend package, which the ml runners name in their inputs.

Iron's own version is not in the key. That is the point: two commits of the
compiler that generate the same C for a program give the same key.

The files a compilation reads are only known once it ran. A build records
that list in `<inputs digest>/<command>.deps`; a later build of the same
command reads the list, hashes the files as they are now, and has its key
before compiling anything. When `<key>.pass` exists the build stops there:
it has checked the program and generated its C, and neither compiles nor
links. `iron run` and `iron test` never stop early.

A build has no key, and its test always runs, when the object cache is off
(`IRON_NO_C_CACHE=1`, `--no-c-cache`, Windows), when the program is compiled
by the link command (`--debug` and any `-g` flag), with raylib, and for
cross and bundle builds.

**The inputs digest** comes from the runner (`tests/support/result_cache.sh`)
and names everything else the verdict depends on:

- the runner script and `result_cache.sh` themselves, by content;
- the fixture source (its directives decide how it is judged) and its
  expected output;
- the mode: the fixture category, the phase gate, the leak detector and
  its version;
- the environment: every `IRON_*`, sanitizer (`ASAN_OPTIONS`, ...),
  `MALLOC_*`, `Malloc*`, `GLIBC_*`, `VALGRIND_*`, `LD_*`, `DYLD_*`,
  `OMP_*`, locale, `TZ`, `CC`/`CXX` and flags variable, without the ones
  that only name a run's scratch files and scheduling; the leak check adds
  valgrind's option files;
- the host: kernel, machine, the C library's version and the size and time
  of its files, the processor model and feature flags, the stack limit.

## Which tests

| Runner | What is skipped |
|---|---|
| `tests/run_tests.sh` (`test_v4_acceptance_N`, `test_quick_fixtures_N`, `test_algorithms`, `test_composite`, `test_manual`) | a build-and-run fixture; the `--no-optimize` build of a regression fixture has its own record |
| `tests/oracles/leak_check.sh` (`test_leak_check_N`) | the run under valgrind or `leaks` |
| `tests/integration/ml/parity/run_parity.sh` (`test_ml_parity`, `test_ml_parity_asan`) | the whole comparison on the CPU; the key also covers the native C++ source, the C++ compiler, the backend package and the processor |

The native C++ side of the ml parity and frontend tests takes minutes to
compile and depends only on its source, the C++ compiler and the backend
package, so the compiled program is kept under `<root>/artifacts/`, named
by those and by every flag of its compilation, and reused by every test
that needs it (`iron_rc_artifact`). The frontend tests
still run both sides every time.

The optimizer parity oracle (`tests/oracles/opt_parity.sh`) is not wired:
it was measured, and skipping its unchanged pairs took it from 36 s to 33 s
while a run that records took 46 s. Its time is two front-end runs per
fixture, which a skip cannot avoid.

Not covered, and run every time: the unit tests of the compiler, the
`check`-only reject corpora, the language server and editor tests, the
fuzzers, the budget and timing tests, anything on a GPU, and every fixture
parked behind `@expected-pass-after`.

## Tests that are never skipped

A pass is reused only for a program whose run depends on nothing but its
binary. `iron_rc_deterministic` decides from the source text, on the side of
running the test:

- every `import` must name one of `math`, `json`, `encoding`, `url`,
  `simd`, `hint`. `crypto` is not on the list: it links the system's
  OpenSSL and draws random salts;
- none of these words may appear anywhere in the file, comments included,
  in any case, where a word ends at anything that is not a letter (so
  `random_int`, `Time.now` and `seed42` count): `spawn`, `await`,
  `parallel`, `pool`, `shared`, `threadsafe`, `thread`, `task`, `chan`,
  `channel`, `mutex`, `lock`, `atomic`, `extern`, `random`, `rand`, `seed`,
  `salt`, `nonce`, `uuid`, `time`, `clock`, `now`, `sleep`, `date`, `env`,
  `argv`, `args`, `stdin`, `read_line`, `file`, `path`, `socket`, `exit`.

So a test that uses threads, tasks, the clock, the network, files,
processes, the environment, a random source or foreign code runs every
time, and a flaky pass is never kept. 735 of the 1229 fixtures under
`tests/integration/v4`, `tests/algorithms`, `tests/composite` and
`tests/manual` qualify.

## Reading the output

A skipped test is reported as such and is in no other count:

```
[RUN ] list_sum ... [SAME] (unchanged since it last passed; not run)
PASS=12 FAIL=0 XFAIL=3 TOTAL=141
UNCHANGED=126 (passed before with the same generated C and inputs; not run. IRON_TEST_NO_RESULT_CACHE=1 runs them)
```

`TOTAL` includes the unchanged fixtures; `PASS` does not. The leak check
prints `UNCHANGED=N` and the ml parity `parity OK: UNCHANGED ...`.

## Running everything

`IRON_TEST_NO_RESULT_CACHE=1` reads no record, writes none, and rebuilds
the kept native programs. Use it:

- for a release: the release runbook sets it for every test run of the
  release;
- for any run whose counts are reported (`scripts/v4_acceptance_report.py`
  sets it);
- when a result looks wrong. If a full run fails a test that a normal run
  skipped, an input is missing from the key: that is a bug in this
  mechanism, to be filed.

CI runners start without `~/.iron/cache`. The `quick` job of the pull
request check ([quick-tests.md](quick-tests.md)) restores the records, for
itself only; no other workflow does, so every other CI run, the release
workflow's included, is a full run today. If another workflow ever restores
them, the release workflow and at least one scheduled run must set the
switch.

Which fixtures a run selects (`IRON_TEST_SHARD`, `IRON_TEST_SAMPLE`,
`IRON_TEST_SAMPLE_PINS`) is not part of the inputs, so the sample of the
quick subset and the acceptance shards share their records.

Records unused for two weeks are removed. Deleting the directory is always
safe.

## Adding a runner

Source `tests/support/result_cache.sh`, then:

```sh
if iron_rc_enabled && iron_rc_deterministic "$fixture"; then
    inputs=$(iron_rc_inputs "my_runner.sh" "file:$0" "file:$rc_lib" "file:$fixture" "file:$expected" "text:$mode")
    rc_dir=$(iron_rc_dir "$inputs")
fi
IRON_BUILD_KEY_FILE="$work/key" IRON_BUILD_KEY_DIR="$rc_dir" "$IRON" build "$fixture"
if [ -n "$rc_dir" ] && iron_rc_unlinked "$work/key"; then
    echo "[SAME] $fixture"        # counted apart from the passes
else
    ...run and judge...
    iron_rc_record "$rc_dir" "$work/key"      # only after a pass
fi
```

Everything the verdict depends on that is not in the binary must be an
argument of `iron_rc_inputs`. When in doubt, add it: a missing input hides
a failure, a superfluous one only runs a test.

`tests/integration/result_cache_smoke.sh` (`test_result_cache_smoke`) tests
the mechanism: the key is stable across output names and directories; a
changed program, runtime source, runtime header, flag or toolchain changes
it and the build links again; through the real fixture runner an unchanged
tree skips every eligible fixture and counts it apart, a failure is never
recorded, and a changed expected output, fixture, flag, runtime or
toolchain runs the affected fixtures again.
