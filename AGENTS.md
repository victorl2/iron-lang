# Working on Iron as an agent

This is the guide for coding agents that work in this repository. [CONTRIBUTING.md](CONTRIBUTING.md) is for people and stays the reference for how a pull request is opened; this file adds what an agent needs to do the work properly without asking.

Iron is a native programming language that compiles to C. The compiler, the runtime and the language server are written in C; the standard library is written in Iron with C underneath. The reference for the language is [docs/language_definition.md](docs/language_definition.md).

## What the project values

1. **Correct before fast or clever.** Iron is used for programs that must not be wrong. A fix that accepts a wrong program is worse than no fix.
2. **A program is safe with the borrow checker off.** The checker is on by default and can be turned off (`--borrow-check=off`, `borrow_check = "off"`). A build without it must still behave correctly or fail loudly: an accepted program never reads freed memory, runs a `drop` block twice, corrupts data or gives a wrong result in silence. "The checked modes reject it" is not a fix.
3. **Solve it in the compiler before changing the language.** Inference, elision and better generated code come before new syntax, annotations or modes.
4. **Breaking changes are allowed and come without compatibility code.** No migration tools, aliases or deprecated spellings. Convert every use in the repository in the same pull request.

## Where things are

| Path | What |
|---|---|
| `src/lexer`, `src/parser`, `src/analyzer` | Front end: tokens, AST, name and type resolution, the borrow checker and the thread rule (`src/analyzer/borrow*`) |
| `src/hir`, `src/lir` | The two intermediate forms, lowering between them, and optimization |
| `src/lir/emit_*.c` and `src/runtime` | C emission and the runtime linked into every program |
| `src/stdlib` | Standard library: `.iron` modules and the C they call |
| `src/ml` | The `ml` library: the C++ bridge to LibTorch, the operator generator and its inventories |
| `src/cli`, `src/project`, `src/fmt`, `src/lsp` | The `iron` and `ironc` commands, packages, the formatter, the language server |
| `editors`, `grammars` | Editor extensions and the tree-sitter grammar |
| `tests` | Unit tests (`tests/unit`), programs that must run (`tests/integration`, `tests/conventional`), programs that must be rejected (`tests/compile_fail`), fuzzers, leak programs, editor tests |
| `docs` | The manual, library guides, and `docs/dev` for how the compiler works inside |
| `scripts` | Build, CI and checking scripts |

Read before you change an area: [docs/compiler_architecture.md](docs/compiler_architecture.md) for the pipeline, [docs/dev/BORROW-CHECK.md](docs/dev/BORROW-CHECK.md) for the checker, [docs/ml.md](docs/ml.md) for the ml library, [docs/failure-convention.md](docs/failure-convention.md) for library API, and [docs/dev/diagnostic-codes.md](docs/dev/diagnostic-codes.md) before adding an error code.

## Build

Iron is built with the toolchain it pins, never with the system compiler.

```sh
scripts/toolchain/install.sh              # once: downloads the pinned toolchain to ~/.iron/toolchain
cmake -S . -B build -G Ninja
ninja -C build
build/ironc --version
```

Keep one build directory per configuration and do not pass `-DIRON_SYSTEM_COMPILER=ON`. `ironc check FILE` type-checks a program, `ironc build FILE` compiles it, `--emit-c` prints the generated C, and `--borrow-check=off` or `strict` replaces the borrow checker's default, `on`.

## Test

```sh
ctest --test-dir build -R '<regex>'       # the tests of what you changed
ctest --test-dir build -L <label>         # unit, integration, ml, lsp, stdlib, codegen, quick
scripts/ci/quick.sh                       # the subset every pull request must pass
IRON_CURRENT_PHASE=37 scripts/ci/ctest_with_retry.sh build 4 "$PWD/build/ci-result" -E benchmark   # the full suite
```

Register a new test in a file of its own next to its sources, `tests/<area>/<name>.test.cmake`, with the same `add_test()` and `set_tests_properties()` as elsewhere (`cmake/TestFiles.cmake` reads every such file; a build finds a new one by itself).
Do not add it to the root `CMakeLists.txt`: every pull request that does meets the others at the same lines.

A pull request runs one check, `quick` ([docs/dev/quick-tests.md](docs/dev/quick-tests.md)). The full suite on every platform runs by hand and before a release ([docs/dev/ci-gates.md](docs/dev/ci-gates.md)). So the proof that a change is right is what you ran yourself: say in the pull request what you ran, on which commit, with counts.

Run these as well, by kind of change:

| You changed | Also run |
|---|---|
| Anything that can alter diagnostics or generated C | `scripts/compare_compiler_output.sh <main-clone> <your-clone> <your-clone> <out-dir>` over the corpus, with `IRON_OFFLINE=1`. Explain every difference. |
| The borrow checker, the thread rule, drops or lifetimes in generated code | The comparison above with `--borrow-check=off`, `on` (the default) and `strict`; the matrices and memcheck tests of the area under valgrind |
| Added or changed a `.iron` file | The tree-sitter gate, `tests/grammars/tree_sitter/parse_fixtures.sh`. New syntax means a grammar change in the same pull request. |
| Memory handling in the compiler or runtime (C code) | The affected unit tests under ASan and UBSan |
| Threads, tasks, channels, locks | The thread fixtures under ThreadSanitizer (`test_borrow_tsan`) |
| Checker or analysis cost | `test_check_cost`, `test_borrow_cost` (instruction counts) |
| The ml library | `tests/integration/ml/run_ml_tests.sh`, with `--gpu` when a CUDA device is present, and the parity tests against native LibTorch |
| Docs with `iron` code blocks | `MD_FILE=<file> scripts/test_doc_examples.sh` |

Rules for reading the results:

- **A pass belongs to a commit.** After a rebase that brought in changes to the code you touched, run the targeted tests again. Run the full suite once, on the final commit.
- **Slow is not failed, and not passed.** A test that hits its time limit on a busy machine is rerun alone before you call it either.
- **Performance tests are manual, not gates.** `test_diagnostic_budget`, `test_ml_check_budget` and `lsp_edit_budget` run with `scripts/perf_manual.sh`. When one is over, compare it with main and report both numbers. Never raise a budget or a timeout to make a test pass.
- **Compare a failure with main before blaming your change,** and name a failure that comes from your environment (no `.git`, no GPU) as that.
- **Say what you did not run:** macOS, Windows, CUDA, the sanitizers.

## Fixing a bug

1. **Reproduce it first**, with the smallest program that shows it, and keep that program as the regression test. A fix lands with a test that fails without it.
2. **Fix the cause for the whole family, not the reported program.** Most bugs here are one mechanism reached in several ways (a view behind a handle, then a handle in a field, then one given to a function value). Write the matrix of shapes, kinds of value by ways of reaching it, as a test. Make every cell pass or name the open issue that holds it.
3. **When an accepted program is unsafe, choose in this order:** make it run correctly (keep, hold or copy what it still reads); else stop it at run time with a message; else make it an error of every build, only when that refuses no correct program or only ones with a rewrite the message gives.
4. **Count the cost to correct programs.** A change that rejects more, or stops more at run time, reports how many programs of the corpus it newly rejects or stops. A correct program your change refuses is a bug of your change.
5. **Probe after the fix.** What you find goes to the same issue as one list, or to a new issue when the cause is new.

## Language and library changes

The manual is the reference. These are settled; do not reopen them or work around them:

- No `dyn` or `any`, as syntax or as vocabulary. A type implements an interface only by declaring `impl`.
- `shared` and `weak` are the handle spellings.
- Interface values are never copied implicitly: they are moved, lent or copied with `.copy()`.
- Moves are explicit (`take()`); there is no implicit move at last use.
- Function types state their return (`func() -> Void`); there is no return-type inference.
- Thread safety is by type (`threadsafe func`, `threadsafe interface`, `[T: ThreadSafe]`).
- `//iron:summary` appears only in the standard library and generated stubs.
- Library failure follows one convention: `T?` for ordinary absence, `Result[T, E]` for an operation that can fail, panic for a broken invariant ([docs/failure-convention.md](docs/failure-convention.md)).

Who decides:

- **You decide, and say so in the pull request:** the fix when there is one sensible fix, implementation choices, diagnostics and their wording, tests, tooling, a small library addition that follows an existing convention. A rule that only refuses programs that are memory-unsafe or racy today is not a design question.
- **Ask on the issue (`needs-decision`):** a real choice that is not a design of the language. Write the options, what each breaks in counts, and your recommendation, then go on with what does not depend on the answer.
- **The maintainer decides (`needs-owner`):** a new or changed rule of syntax or semantics that refuses or changes programs people would reasonably write, new annotations, or a major library design. Never settle one of these by merging.

## Issues

- File a bug you find without asking: a reduced program, what happens, what should happen, the output of `ironc --version`.
- Search the open issues of the area first. If your program fails for the cause of an open issue, add it there as a line. A new issue is for a new cause.
- Priority: `P0` when a build of an accepted program, with the checker on or off, reads freed memory, corrupts data or gives a wrong result; `P1` when the checker should reject a program and does not while the build without it behaves correctly or stops, or refuses a correct program people would write; `P3` for polish, which goes as one line into the open issue `Minor findings: <area>`.
- An issue labelled `tracking` is on hold or is a list: do not start work on it.

## Branches and pull requests

- Before writing code, look for an open pull request or a pushed branch for the issue, and read all its comments. Continue that work; do not start again beside it.
- One pull request per issue or per tightly related group. Commit messages say what changed and why. Do not add co-author trailers or tool attribution lines to commits or pull requests.
- Bring a branch up to date with `git fetch origin && git rebase origin/main`. Never resolve a conflict by taking a whole side, and never commit your tree on top of a newer main: `quick` fails when a branch takes back what main merged.
- Before merging, read `gh pr diff <n> --name-only`: every file in it is one you meant to change.
- New or changed manual text that describes unreleased behaviour goes between `<!-- unreleased -->` and `<!-- /unreleased -->`, or the site tests in `quick` fail ([docs/dev/site-and-releases.md](docs/dev/site-and-releases.md)).
- In the ml library, the bridge ABI number is taken just before merging, as the next one free on main and in the open pull requests.
- If you stop before the work is merged, push everything to the branch and write the state on the issue for someone with a fresh clone: branch and head commit, cause and approach, each gate with the commit it ran on and its counts, what failed and why, and what is left in order.

## Reporting

Report what happened, not what you hoped. State what failed, what was skipped and what you did not verify. A number you did not measure does not go in a report or a pull request. Leave nothing running when you finish.
