# Fuzzing

Iron's compiler and language server are fuzzed with libFuzzer, nightly in CI
and by hand before larger changes land. This page covers what is fuzzed, how
to run it, how to read and triage a failure, and how to turn a finding into a
fix with a regression test. Programs written in Iron fuzz their own code with
`iron test --fuzz` (manual, section 10.2.1), which has nothing to do with these
targets.

## Targets

| Target | Binary | Input | What it drives |
|---|---|---|---|
| `parser` | `build/tests/fuzz/fuzz_parser` | Iron source bytes | lexer and parser |
| `typecheck` | `build/tests/fuzz/fuzz_typecheck` | token blob (`tests/fuzz/iron_gen.c`) | parser, resolve, typecheck |
| `hir_to_lir` | `build/tests/fuzz/fuzz_hir_to_lir` | token blob | the above, HIR lowering, HIR to LIR |
| `check` | `build/tests/fuzz/fuzz_check` | Iron source bytes | analysis as `ironc check` and the language server run it (stdlib prelude, broken buffers included), formatter idempotence |
| `compress_zstd`, `compress_gzip`, `compress_lz4`, `compress_zlib` | `build/tests/fuzz/fuzz_compress_zstd` (and `_gzip`, `_lz4`, `_zlib`) | bytes | the decoders and encoders of the `compress` module: the input as an archive (whole, through a reader in pieces, by lines; the three must agree) and as data (compressed whole and through a writer, read back) |
| `lsp_frame` | `build/tests/fuzz/lsp/fuzz_lsp_frame` | bytes | Content-Length framing |
| `lsp_json` | `build/tests/fuzz/lsp/fuzz_lsp_json` | bytes | JSON parsing into the arena |
| `lsp_dispatch` | `build/tests/fuzz/lsp/fuzz_lsp_dispatch` | bytes | method lookup and routing |
| `lsp_didChange` | `build/tests/fuzz/lsp/fuzz_lsp_didChange` | bytes | document edits |

The compiler targets start from a corpus generated at build time
(`iron_seed_blobs`, written to `build/tests/fuzz/corpus/<target>/`) and use the
dictionary `tests/fuzz/iron.dict`. The LSP corpora are in the tree under
`tests/fuzz/lsp/<target>/corpus/`.

`tests/fuzz/iron_gen.c` turns token kinds into source text. It switches over
every token kind, and it is compiled in every normal build
(`iron_fuzz_gen_check`), so adding a keyword or token without teaching the
generator about it fails the build under `-Werror=switch-enum`. Add the new
spelling to `iron_gen_keyword_lit` and, for keywords, to `iron.dict`.

The compress targets (`tests/fuzz/compress/fuzz_compress.c`) start from
the archives the reference tools wrote, `tests/integration/compress/fixtures`,
and take no dictionary. The same source builds without libFuzzer in every
normal build (`test_compress_fuzz`): the tests `compress_fuzz_zstd`,
`compress_fuzz_gzip`, `compress_fuzz_lz4` and `compress_fuzz_zlib` run it
over 6,000 archives changed at random with a fixed seed, and the
sanitizer builds run it instrumented. For a longer run by hand, with any seed:

```sh
build/tests/unit/test_compress_fuzz zstd 2000000 7 tests/integration/compress/fixtures
```

`Lz4.compress_block`, `decompress_block`, `compress_frame` and
`decompress_frame` are written in Iron, so their fuzzer is an Iron
program, `tests/integration/compress/lz4_buffers.iron`. It changes blocks
and frames at random and compares what Iron and liblz4 say of each: both
refuse it for the same reason, or both give the same data. Bytes around
the output buffer must not change. `test_compress_ops` runs it with a
fixed seed, and `test_compress_ops_sanitized` with AddressSanitizer and
UBSan. For a longer run by hand, with any seed:

```sh
build/ironc build tests/integration/compress/lz4_buffers.iron -o lz4_buffers
./lz4_buffers fuzz 1000000 7 tests/integration/compress/fixtures
```

`Zlib.compress_into` and `decompress_into` have the same kind of fuzzer in
`tests/integration/compress/zlib_buffers.iron`, which needs no fixtures
(`./zlib_buffers fuzz 1000000 7`). It compares with `Zlib.decompress`, so
with zlib.

The engine of the `regex` module (`src/stdlib/regex_engine.iron`, #3396) is
written in Iron, and `test_regex_engines` runs it over 20,000 patterns and
texts made from pieces of the syntax with a fixed seed. One pattern in four is
built around a literal, for the search that reads back from it and the groups
filled in one pass. Every way of asking for the matches must agree with the
simulation, which uses no automaton, also in a build that gives the automaton
almost no memory. The answers are those of the engine in C this one was
written after: their digest is in `regex_engines.sh`. `test_regex_ops` has the
cases of Rust's regex and compares with Python's `re`. For more patterns, or
another seed:

```sh
tests/integration/regex/regex_engines.sh build/ironc 1000000 7
```

The image module is written in Iron as well. Its fuzzer is the last part of
`tests/integration/image/image_ops.py`: small PNG files of every kind,
changed at random, with their checksums put right again. A reader in Python
that shares nothing with the library says what each has to give.
`test_image_ops` runs it with a fixed seed, and `test_image_ops_sanitized`
with AddressSanitizer and UBSan. For a longer run by hand:

```sh
tests/integration/image/image_ops.py build/ironc --count=100000 --seed=7
```

`tests/integration/image/jpeg_ops.py` does the same for JPEG
(`test_jpeg_ops`, `test_jpeg_ops_sanitized`), with changes in the headers as
often as in the bits. `tests/integration/image/webp_ops.py` draws WebP files
from chance, of both kinds (`test_webp_ops`, `test_webp_ops_sanitized`). With
`--dwebp=PATH` it compares them with that program of libwebp 1.3.2.

The sqlite module is fuzzed through a program that uses it.
`test_sqlite_read` has SQLite write databases of random shapes, compares
what the module reads with what SQLite answers, and then changes bytes in
them: each damaged file has to give rows or an error, and one in which
SQLite's own `integrity_check` finds nothing has to read as SQLite reads
it. For a longer run, with a seed, the number of databases and the number
of damaged files:

```sh
python3 tests/integration/sqlite/sqlite_read.py build/ironc /tmp/sqlite 7 500 50000
```

With `SQLITE_TOOL` set to another build of
`tests/integration/sqlite/sqlite_dump.iron`, one with sanitizers for
instance, that program is tested.

`test_sqlite_select` compares the answers to `SELECT` statements in the same
way, for a list of statements, for statements made at random and for ones
with words taken out, doubled or changed. Its arguments are a seed and the
number of statements; `SQLITE_TOOL` is a build of
`tests/integration/sqlite/sqlite_query.iron`:

```sh
python3 tests/integration/sqlite/sqlite_select.py build/ironc /tmp/sqlite 7 100000
```

## The fuzz workflow

Fuzzing is not part of the CI path: `.github/workflows/fuzz.yml` has no
schedule and Full CI does not start it. It runs every target for 10 minutes
when it is started by hand:

```sh
gh workflow run fuzz.yml --ref <branch>
```

Run it on a branch that touches the lexer, parser, analyzer or lowering before
merging; it does not run on pull requests otherwise.

* **Seed.** The seed is the workflow run number, so each night explores new
  paths. It is printed at the start of the fuzz step (`seed=N`).
* **Corpus.** New coverage is written to `fuzz-corpus/<target>`, which is
  cached across runs, so the corpus keeps growing night over night.
* **Limits.** `-timeout=10` (a single input running longer is a hang),
  `-malloc_limit_mb=2048` (a single allocation larger than that is a bug),
  `-rss_limit_mb=4096` (total memory), `-max_len=8192`.
* **On a failure**, the artifacts are uploaded as `fuzz-crashes-<target>-<run>`,
  `scripts/fuzz_crash_to_fixture.sh` minimizes each one and opens (or comments
  on) a `fuzz-crash` issue keyed by the top three stack frames, and the job
  fails.

A second job, `borrow`, builds `ironc` and runs 4,000 programs of the
borrow checker's differential test (`prog_fuzz.py borrow`, seeds from
1,000,000 plus 4,000 times the run number). Its job summary has the
outcomes and, by rule, the rejected programs that never stopped at a
run-time check, and how the stamps and summaries of the `life`, `iter`
and `consume` programs compare with the reference model of the rules;
`borrow_summary.json`, `borrow_results.jsonl` and any failing program are
uploaded as `fuzz-borrow-<run>`, and a disagreement with the run or with
the model fails the job (docs/dev/BORROW-CHECK.md, "Run-time checks as an
oracle" and "The reference model").

## Running locally

Fuzzing needs clang with libFuzzer. Run it on Linux in a container with a
memory cap, for example
`podman run --rm --memory=32g -v "$PWD":/work:Z -w /work iron-dev bash`.

```sh
cmake -S . -B build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_C_COMPILER=clang -DIRON_ENABLE_FUZZING=ON
cmake --build build-fuzz --target fuzz_parser fuzz_typecheck fuzz_hir_to_lir \
      iron_seed_blobs fuzz_lsp_frame fuzz_lsp_json fuzz_lsp_dispatch fuzz_lsp_didChange

export ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:symbolize=1
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
mkdir -p crashes
build-fuzz/tests/fuzz/fuzz_parser -seed=11 -max_total_time=1200 \
    -timeout=10 -max_len=8192 -rss_limit_mb=4096 -malloc_limit_mb=2048 \
    -dict=tests/fuzz/iron.dict -artifact_prefix=crashes/parser- \
    build-fuzz/tests/fuzz/corpus/parser
```

Run the three compiler targets in parallel, each with two or more different
seeds (`-seed=11`, `-seed=23`, ...): every new seed tried so far reached code
the earlier ones had not. Twenty minutes per seed is a good pre-merge round
for a parser or lowering change.

The nightly job builds with the runner's system clang (18), which reports
some undefined behaviour that the pinned clang no longer reports, null
pointer plus zero in C among them (#2040). So a sanitizer build with the
pinned toolchain can pass while the nightly targets stop on their seeds.
`scripts/ci/ubsan_trap_sweep.py --clang clang-18 --build-dir /tmp/build-trap`
builds `ironc` with that clang and `-fsanitize=undefined
-fsanitize-trap=undefined` (no sanitizer runtime needed), runs `ironc check`
on every `.iron` file under `tests/` and on an empty file with
`IRON_STDLIB_WHOLE=1`, and fails when a run traps. It exits 77 when the
clang it is given does not report null pointer arithmetic. It does not
link libFuzzer, so it also works where the fuzz targets cannot be built.

## Reading a failure

libFuzzer names the artifact after what happened:

| Artifact | Meaning | First step |
|---|---|---|
| `crash-<hash>` | ASan or UBSan report, abort, or ICE | replay it and read the stack |
| `timeout-<hash>` | one input ran past `-timeout` | replay it; usually a loop that does not consume a token |
| `oom-<hash>` with content | one input allocated too much | replay with `-malloc_limit_mb=512` to get the allocating stack |
| `oom-da39a3ee...` (empty input) | memory grew across many inputs | a leak per input, see below |
| `leak-<hash>` | LeakSanitizer report (only with `detect_leaks=1`) | read the allocation stack |

`da39a3ee5e6b4b0d3255bfef95601890afd80709` is the SHA-1 of the empty input:
when an `oom-` artifact has that name, no single input is to blame.

Replay one input, and shrink it:

```sh
build-fuzz/tests/fuzz/fuzz_parser -runs=1 crashes/parser-timeout-...
build-fuzz/tests/fuzz/fuzz_parser -minimize_crash=1 -timeout=3 \
    -max_total_time=300 -exact_artifact_path=min crashes/parser-timeout-...
```

For the `parser` target the input is Iron source, so the minimized file can be
fed to `ironc check` directly. libFuzzer's minimization keeps whatever still
triggers the failure, which may still be noise; reducing it further with a
line-then-character delta debugger (drop a chunk, keep the drop if
`ironc check` still hangs or crashes under a 1 GB `ulimit -v`) usually ends in
a readable reproducer of a few dozen bytes. Mount the tree at the path the
build used when running `ironc` in a container, or it cannot find its stdlib.

## Leaks per input

An empty `oom-` artifact means something leaks on every input. To find it,
run the target with LeakSanitizer on for a short while:

```sh
ASAN_OPTIONS=detect_leaks=1:fast_unwind_on_malloc=0:malloc_context_size=8 \
    build-fuzz/tests/fuzz/fuzz_hir_to_lir -runs=3000 build-fuzz/tests/fuzz/corpus/hir_to_lir
```

and group the reported stacks by their first frame outside `stb_ds.h`. For the
analysis as the LSP runs it, link a small driver against the Debug libraries
(`-fno-omit-frame-pointer -fno-inline`) that calls `iron_analyze_buffer` on
every `tests/integration/v4/*/*.iron`, frees the diagnostics and the arena,
and run it under the same options; whatever LeakSanitizer reports is leaked on
every edit in the language server.

Heap structures that hang off arena objects (stb_ds arrays and maps) are
released with the arena through `iron_arena_on_free` and `iron_arena_own_arr`
(`src/util/arena.h`). `tests/unit/test_arena_hooks.c` runs with leak detection
on in Linux sanitizer builds; extend it when a new structure is handed to the
arena.

## Common causes

* **A recovery loop that does not consume.** A body loop that reports an error
  and calls `iron_parser_sync_stmt` stops on statement keywords (`val`, `if`,
  `return`, ...) without moving, and the loop reports the same error forever.
  Use `iron_parser_sync_member`, which always moves forward, or guard the loop
  with the position at its start (`if (p->pos == start) break;`). Interface,
  patch and match bodies and function type parameters had this.
* **Appending to an array while iterating it.** stb_ds `arrput` may move the
  array; a loop holding the old pointer reads freed memory. Lowering a nested
  `defer` did this.
* **Unbounded recursion** in lowering (`return` inside `defer` re-entered the
  defer cleanup forever).
* **Harness teardown.** A target that does not free what it builds (token
  arrays, HIR and LIR modules) leaks per input; teardown should mirror
  `src/cli/build.c`.

## The tools: language server, formatter, tree-sitter grammar

Three Python fuzzers drive the tools the way editors and users do. They
need only Python 3 and a build (`ironls`, `ironc`); run them against an
ASan+UBSan build. Each takes `--seed` and is deterministic for a seed
(apart from timing), writes failing cases under `--out`, and has a short
fixed-seed ctest entry (`lsp_fuzz_short`, `fmt_fuzz_short`,
`test_tree_sitter_differential`).

**`tests/fuzz/lsp_fuzz.py`** plays editing sessions against `ironls`:
documents from the corpus and from the `prog_fuzz.py` generators, random
incremental edits (typing one character at a time, pasting fragments of
other files, deleting spans, unbalanced braces, half-typed strings and
interpolations, characters outside the BMP), several changes in one
notification, close/reopen churn, `$/cancelRequest`, and requests of every
kind at random positions (inside surrogate pairs and past the end of lines
too) under the utf-16 and utf-8 encodings. It checks that the server does
not exit, hang (per-request deadline) or print a sanitizer report, that
it does not drift from the client's text (it sends ironls's `contentHash`
extension with every change), that responses are well formed (ranges
inside the document and on character boundaries, no overlapping edits,
semantic tokens that decode, no duplicate diagnostics, parents containing
children), and that the published diagnostics agree with `ironc check`.

```sh
python3 tests/fuzz/lsp_fuzz.py --ironls build/ironls --ironc build/ironc \
    --seed 1000 --sessions 200 --steps 400 -j 6 --out lsp-fuzz
# a failing session, replayed and reported (unanswered requests, crash
# notices, sanitizer reports, peak RSS):
python3 tests/fuzz/lsp_fuzz.py --ironls build/ironls --replay lsp-fuzz/fail/<seed>/session.jsonl
# the server's diagnostics for one file next to ironc check's:
python3 tests/fuzz/lsp_fuzz.py --ironls build/ironls --ironc build/ironc --show file.iron
```

`at_failure_<name>.iron` in a failure directory is the text the failing
response was computed on. On a file that does not parse, `ironc check`
and the server report different follow-on errors by design (the CLI
drops a broken statement, the server keeps the partial tree), so only the
first syntax error is compared there.

**`tests/fuzz/fmt_fuzz.py`** formats corpus and generated programs and
perturbations of them (indentation, tabs, trailing whitespace, blank
lines, comments, CRLF, final newline) and checks idempotence, that every
comment survives, that diagnostics are unchanged, that `ironc fmt` refuses
only files that do not parse, that a perturbation of horizontal whitespace
or line ends formats like the original, and with `--ironls` that
`textDocument/formatting` and a whole-document `rangeFormatting` give what
`ironc fmt` writes. `--run` builds and runs each program before and after
formatting and compares the output.

**`tests/fuzz/ts_diff.py`** gives the tree-sitter grammar and the
compiler's parser the same generated programs and mutants of them and
reports where they disagree: `ts-rejects` (the compiler accepts, the
grammar has ERROR nodes: an editor marks valid code) and `ts-accepts`
(the grammar is looser than the language). `--reduce FILE --keep REGEX`
shrinks a disagreement. It needs `tree-sitter` (0.26.x, as the committed
parser; `tree-sitter generate --js-runtime native` regenerates it without
Node).

## Turning a finding into a fix

1. Reduce the input to a readable reproducer and confirm it fails on the
   current build (`ironc check` hangs, crashes or aborts).
2. Fix the cause, and look for the same pattern elsewhere (the other body
   loops, the other callers).
3. Add a regression fixture:
   * a program that must be rejected goes to
     `tests/integration/v4-fail/regressions/<name>.iron` with the expected
     diagnostic code in `<name>.expected`. If the output contains a syntax
     error (E0002, E0101, E0102), the first one must be the expected code;
     `scripts/grammar_check.py --negative` also requires the manual's grammar
     to reject fixtures whose expected code is a parse error;
   * a program that must run goes to `tests/integration/v4/regressions/` with
     its exact output in `<name>.expected`, and should pass the valgrind leak
     oracle (`tests/oracles/leak_check.sh`).
4. Confirm the fixture fails without the fix and passes with it, replay the
   original artifact, and run the full suite, including the ASan/UBSan build.
5. Fuzz the affected targets again with new seeds before merging; fixes have
   uncovered the next bug behind them more than once.

## Program fuzzers

`tests/fuzz/prog_fuzz.py` generates whole Iron programs, computes their
expected output with a Python model written from the manual, compiles them
with `ironc` and compares (its docstring lists the areas and options). The
statement-model areas (`stmt`, `coll`, `obj`, `closure`, `conc`, `arena`,
`num`, `generic`, `ptr`, `comptime`) share `pf_lang.py`; the areas built on
`pf_seg.py` assemble a program from independent segments whose output is
computed while generating: `sync` (locks, channels and tasks with owning
elements, panics in tasks), `arenax` (arenas with interfaces, generics,
closures and threads), `jsonp`, `crypto` and `http` (the standard library
modules, a server and its clients in one program).

```sh
python3 tests/fuzz/prog_fuzz.py sync build/ironc /tmp/pf 1 500 -j8 --runs 2
python3 tests/fuzz/prog_fuzz.py jsonp build/ironc /tmp/pf 1 200 -j4 --valgrind
python3 tests/fuzz/prog_fuzz.py sync build/ironc /tmp/pf 1 200 -j4 --tsan /tmp/rt_tsan
python3 tests/fuzz/prog_fuzz.py conc build/ironc /tmp/pf 1 50 -j2 --helgrind /tmp/rt_vg
python3 tests/fuzz/prog_fuzz.py http build/ironc /tmp/pf 7 --reduce
```

The `borrow` area also has areas that are drawn only when the environment
variable `PF_BORROW_AREAS` names them, each with a ctest of its own
(`tests/fuzz/pf_borrow_areas.py`, the `OWN` table). `paramcheck` (ctest
`prog_fuzz_borrow_paramcheck`, #2219) is the one for null checks that other
code can undo: a check of a `var` parameter, which is the caller's variable,
or of a field path through a `shared` handle. Each program draws the form
of the check (`if`, an early return, `while`, `and`, `else`, `not`), how
other code reaches the place (a global, a closure of the caller, the same
variable given to two `var` parameters, a second handle), and what stands
between the check and the read: one of the places where code runs that the
function cannot see into, from the list in `src/analyzer/unseen_code.h` (a
call, a construction, a `copy`, `drop` or `to_string` block, a write
through another name, a loop, a `defer`, a later operand of the same
operation, and so on; `PC_ENDERS` names them). The oracle is exact in both
directions. A read after such a place must be one E0204 (one E0377 where
the place is an operand used in place) in the default mode and an error
with `--borrow-check=on` and `=strict`, whether the hidden code assigns
null or only counts: an accepted program is `missed`. A near miss (the
read comes first, the value is read into a `val`, the place is checked
again, only writes of numbers and locals stand between, the check is made
in every round of a loop) must be accepted in the three modes, run clean
under valgrind and print the output the generator computed: a rejected one
is `over_reject`. The area found that a read in the condition of a loop begun after
the check was accepted (the condition runs again after the body), for a
`var` parameter, a field path and a plain local alike.

```sh
PF_BORROW_AREAS=paramcheck PF_BORROW_MEMCHECK=1 python3 tests/fuzz/prog_fuzz.py \
    borrow build/ironc /tmp/pf 1 700 -j4 --cached-runtime /tmp/pf_rt
```

### Mutations whose outcome is known

`cg_fuzz.py --suite mutate` (`pf_mutate.py`) changes programs at random and
can only ask that nothing crashes. The `mutpair` area (`pf_mutpair.py`,
ctest `prog_fuzz_mutpair`, #3342) makes one change whose effect is known in a
program that says where it goes:

| Rule | The mutation | What must happen |
|---|---|---|
| `move_free` | what ends a value (`free`, an arena's `reset` or `restore`, `clear`, `take`, `null` assigned, ...) moves before the last use | a diagnostic, or a stop with the message for that value |
| `invert_guard` | the condition of an `if` or a `while` is turned around | a stop (index, division, empty list, missing key), a diagnostic (a null check, a type test), or a failing `test` block |
| `le_bound` | `i < len` becomes `i <= len` | a stop with an out of bounds message; a failing `test` block where nothing is indexed |

Each pair records what is required with the checker off and with it on, the
diagnostics that count and the text of the stop. The program as written must
be accepted and print what the generator computed. The mutant is then
checked, built and run in the default mode, with `--borrow-check=off` and
with `--borrow-check=on`, some with `--release`, `--debug`, `--debug-build`
or `--no-optimize`. What it prints before it stops must be the beginning of
the right output, so a stale value that is printed before the stop counts
too. A mutant that is not killed as required is a survivor, and the run
fails.

```sh
python3 tests/fuzz/prog_fuzz.py mutpair build/ironc /tmp/mp 1 2000 -j8
python3 tests/fuzz/prog_fuzz.py --gen mutpair 17      # the program, the mutant, what is required
```

The run ends with a table by rule and mode (how many ran, by what they were
killed, how many survived), also in `OUTDIR/mutpair_summary.json`. For each
survivor `OUTDIR/fail/` has the program, the mutant, what happened, and
`NAME.min.iron`, the mutant with everything deleted that the survival does
not need (`PF_MUTPAIR_MIN=0` leaves that step out). File a survivor as an
issue and add its rule, shape, mode and issue to `KNOWN` in `pf_mutpair.py`:
it is then counted under `known` and does not fail the run. Remove the entry
with the fix. A new shape is a function that returns the marked program, its
output and what is required; the marks are listed above `known_mutant` in
`pf_mutate.py`.

`--asan RTDIR` and `--tsan RTDIR` build a sanitizer runtime into RTDIR
(OpenSSL included where its headers are installed). `--helgrind RTDIR` and
`--drd RTDIR` build programs and runtime at `-O0` with the runtime's
happens-before annotations (`IRON_VALGRIND_ANNOTATE`) and run with
`tests/fuzz/valgrind_threads.supp`: neither tool models C11 atomics, and
without these every report is a refcount, a string literal's one-time
initialization or glibc's thread stack cache. A failing program is kept
under `OUTDIR/fail/`; `--reduce` shrinks it (segment programs lose whole
segments). The `crypto` area cross-checks AEAD ciphertexts with Python's
`cryptography` package when it is installed (`pip install --target DIR
cryptography` and `PYTHONPATH=DIR` work in the iron-dev container).

## JSON on every target

`tests/json/targets/targets.py` (#3343) builds one program over the `json`
module with `--simd=off`, `--simd=baseline`, the default dispatch, and for
WebAssembly with and without SIMD, and gives each the same documents. For
every document the program prints what `Json.parse`, `JsonDoc.parse`,
`JsonDoc.vector` and `JsonReader` say (the value with the bits of each float,
or the error with its byte offset, line, column and text), the verdict of
`Json.validate`, the text the value is written as, and the result under small
limits. Every line must equal the one of the scalar build. The documents are
a fixed corpus that puts characters of two to four bytes, escapes, runs of
backslashes, malformed UTF-8 and errors at every offset around the edges of
the 64-byte blocks, and random documents and mutants of
`tests/json/fuzz/gen.py` moved by a prefix.

```sh
python3 tests/json/targets/targets.py build/ironc /tmp/jt 7 200000 --web require
python3 tests/json/targets/targets.py build/ironc /tmp/jt 0 0 --batch doc.hex
```

The WebAssembly builds need `emcc` and `node` on `PATH`; without them the
native builds are compared and the run says so (`--web require` fails
instead). A document two builds disagree about is written to
`OUTDIR/fail/`, with both lines and the fields that differ. ctest runs a
short window (`prog_fuzz_json_targets`), the `web` workflow the same window
with the WebAssembly builds, and `fuzz.yml` 200,000 documents.

## Shapes and operations

`tests/fuzz/shape_fuzz.py` (generator: `tests/fuzz/shape_gen.py`, #1194)
looks for the bugs found where less-used features meet. It generates
well-typed programs from a type grammar. The shapes are lists, maps,
optionals, tuples, plain objects, objects with `copy` and `drop` blocks,
enums with payloads, interfaces with several implementors, closures,
`shared`, `weak`, `shared [T]`, a generic object and a generic enum,
`Box[T]` cells (of an `Int`, a `Bool` or an object, sometimes null),
fixed `[T; 2]` and bounded `[T; <=3]` vectors, nested up to depth 3.
Each program has a few probes, each a function of
its own. A probe applies one operation to values of a random type: a
literal, destructuring, `match`, interface dispatch, copy, move (`take`),
drop (pop, remove, clear, overwrite, reassignment, scope exit), push and
put, a return, a closure capture, `defer`, or a field assignment. It
prints the values through a show function the program declares per type.
The expected text comes from a model of the values.

Every program is checked against these oracles:

- it builds (`reject`: a diagnostic, `cc`: C the C compiler refuses,
  `ice`: a compiler crash);
- valgrind reports nothing (`memory`) and the program does not crash;
- `live 0` after each probe (`drops`). Each object with a `drop` block
  counts its constructions and copies in `made` and its drops in
  `dropped`, so every value a probe made has been dropped exactly once by
  the time the probe returns;
- the output is the model's (`wrong`);
- `--no-optimize`, `--debug` and `--release` builds print the same
  (`parity`);
- each ill-typed variant is rejected by `ironc check` (`accept`). A
  variant changes one written type (a binding annotation, a destructuring
  pattern's type, a function's result type, the element type of a list
  that is pushed to) so that the value no longer has it.

```sh
python3 tests/fuzz/shape_fuzz.py run build/ironc /tmp/sf 1 500 -j8 --reduce
python3 tests/fuzz/shape_fuzz.py run build/ironc /tmp/sf 1 200 -j4 --asan /tmp/rt_asan
python3 tests/fuzz/shape_fuzz.py --gen 17          # one program, its output, its variants
```

`--reduce` shrinks one program per distinct failure. It first finds the
one probe that still fails, then tries programs of the same operation at
a lower type depth, then deletes lines and blocks while the failure keeps
its signature. The signature is the kind, the normalized first error and
the operation, and it is also how failures are grouped. `OUTDIR/report.md`
lists the distinct failures with their reduced programs, and the coverage
table: for each shape and operation, the programs exercised and
generated. `OUTDIR/fail/<kind>_<hash>/` holds the original and reduced
programs. Failures of open issues are listed in `KNOWN` in
`shape_fuzz.py`. They are counted but do not fail a run; remove the entry
when the issue is fixed.

ctest runs fixed seeds (`shape_fuzz`, label `fuzz`) and every program in
`tests/fuzz/regressions/shapes/` (`shape_fuzz_regressions`). A
`NAME.iron` there must print `NAME.expected` with every pipeline and be
clean under valgrind, and a `NAME.reject.iron` must be rejected by
`ironc check`. Reproducers of bugs that are still open wait in
`regressions/shapes/open/`, which is not run; move one up when its issue
is fixed. The nightly `shapes` job in `fuzz.yml` runs 1500 programs from a
seed that moves with the run number, reduces the failures and writes
`report.md` to the job summary.

## The asset decoders of raylib

`fuzz_raylib_assets` gives fonts, pictures, sounds and 3D models to the
loaders of the raylib binding and uses what they return (#1972, #3495). It is
run by hand, not every night. The files of `tests/raylib/assets/good` are its seeds:

```sh
cmake -S . -B build-fuzz -G Ninja -DIRON_ENABLE_FUZZING=ON \
      -DIRON_SYSTEM_COMPILER=ON -DCMAKE_C_COMPILER=clang -DCMAKE_C_FLAGS=-O2
ninja -C build-fuzz fuzz_raylib_assets
mkdir -p corpus && cp tests/raylib/assets/good/font.ttf corpus
IRON_FUZZ_ASSET=.ttf build-fuzz/fuzz_raylib_assets corpus -max_len=8192 \
    -timeout=60 -rss_limit_mb=4096 -malloc_limit_mb=2048 -max_total_time=600
```

A file it finds goes to `tests/raylib/assets/bad` through `make.py` there,
where `test_stdlib_raylib_assets` loads it in every run of the suite.
