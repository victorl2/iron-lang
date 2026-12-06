# JSON benchmarks

Throughput of the `json` module against simdjson (DOM and On-Demand),
yyjson and RapidJSON, on the standard corpora and on a file of many small
documents. It is the baseline a rewrite of the module is measured against;
the current figures are in [RESULTS.md](RESULTS.md).

```sh
bench/json/run.sh build/ironc --native --repeat 3 --cpu 2 --out results.txt
bench/json/table.py results.txt                    # markdown tables, default build
bench/json/table.py results.txt --variant native   # the -march=native build
```

`run.sh --quick` is a smoke test (twitter.json and the small documents, few
samples). `fetch.sh` downloads everything into `$JSON_BENCH_DIR` (default
`~/.cache/iron-json-bench`) and checks it against `SHA256SUMS`.

## Inputs

| File | Size | What it stresses |
|---|---:|---|
| twitter.json | 0.63 MB | API response: strings with escapes and non-ASCII text, nested objects |
| citm_catalog.json | 1.7 MB | many small objects, integer heavy, repeated keys |
| canada.json | 2.3 MB | GeoJSON: nearly all floating point numbers |
| gsoc-2018.json | 3.3 MB | long strings, few numbers |
| mesh.json | 0.72 MB | arrays of floats and integers |
| numbers.json | 0.15 MB | one array of floats |
| github_events.json | 65 KB | 30 GitHub events with nested actors, repositories and payloads |
| api.json | 1.12 MB | the original REST response with 2,600 user records |
| small-repeat.ndjson | 1.78 MB | 4,096 independent calls on the original 434-byte small.json request |
| small.ndjson | 13 MB | 40000 documents of 150 B to 2 KB, one per line: user records, orders and events, each parsed on its own as a service handles request bodies |

The downloaded corpora come from a pinned simdjson-data commit. `gen_small.py`
generates the varied requests in small.ndjson. `gen_api.py` reproduces api.json
and small.json byte for byte from the earlier benchmark at `4cf96357`.
The repeated-request workload batches the same small.json input for each timing
sample. Each document is still parsed in a separate call.

The final table compares the release Iron binary with each reference on the
same input. The eager-tree columns time `Json.parse`. The tape + tree
columns include both `JsonDoc.vector` and materializing its root with
`value()`. For issue #658 the proposed targets are 90% of simdjson stage one
for validation on Twitter, CITM and GSOC, at least 100% of yyjson and 75% of
simdjson DOM for tree construction, and at least 100% of yyjson for writing.
Iron validation also checks the JSON grammar and numeric range. The simdjson
stage-one measurement covers structural indexing and UTF-8.

## Modes

| Mode | Iron | simdjson DOM | simdjson On-Demand | yyjson | RapidJSON |
|---|---|---|---|---|---|
| parse | `Json.parse` (tree) | `dom::parser::parse` | - (lazy: see traverse) | `yyjson_read` | `Document::Parse` |
| tape / tape_vector | parse directly to `JsonDoc` with the native scanner or the Iron SIMD scanner | - | - | - | - |
| parse_vector | parse with `JsonDoc.vector` and materialize the complete tree with `value()` | - | - | - | - |
| stage1 | - | run the structural and UTF-8 scan on a padded input, reusing the parser allocation | - | - | - |
| validate | `Json.validate_with` (checks structure, text and numeric range) | `parse` (its tape is the validation) | - | `yyjson_read` (no validate-only API) | SAX `Reader` with a null handler |
| serialize | `to_string()` of the parsed tree | `minify` of the parsed DOM | - | `yyjson_write` | `Writer` over the parsed `Document` |
| traverse | parse, then visit every value | parse, visit | iterate, visit (materializing every scalar) | read, visit | parse, visit |
| small_parse / small_validate | the same per document | same, parser reused | - | same | same |
| small_select | parse to a `JsonDoc`, read `id`, `email`, `active` | same | iterate, find the three fields | `yyjson_obj_get` | `operator[]` |
| small_serialize | serialize each parsed document | - (one DOM per parser) | - | same | same |

Every timed iteration includes freeing what it built (an Iron tree is
dropped inside the timed block). simdjson gets its inputs padded before
timing, as its API requires. RapidJSON parses with full precision and UTF-8
validation (`kParseFullPrecisionFlag | kParseValidateEncodingFlag`) so that
it does the work the other parsers do; a new `Document` per small document
means a new allocator each time, as a handler that does not pool them would.

## Method

- **Compilers.** Everything is built by the Iron toolchain's pinned clang
  (the one `ironc` uses). The references are compiled at `-O3` with the
  default target (x86-64 baseline on Linux, apple-m1 on macOS), as a release
  binary would be. The Iron program is built as `ironc build --release`
  builds it (`-O2`), and also at `-O3` through a wrapper toolchain that
  appends flags (`IRON_TOOLCHAIN`). `--native` repeats everything with
  `-march=native` (`-mcpu=native` on arm64).
- **Timing.** Each measurement is its own process: read the input, run the
  operation `warmup` times (default 5), then time `samples` iterations
  (default 25) with a monotonic clock. A cell reports bytes / median time in
  GB/s (10^9 bytes per second) and the median absolute deviation relative to
  the median. With `--repeat R` the sweep runs R times and a cell shows the
  median of the run medians and the spread between runs.
- **Caches.** By default caches are warm: the same input is parsed again and
  again (twitter.json and smaller fit in L2; the larger corpora do not fit in
  L1/L2 either way). `--cold` adds a parse measurement that sweeps a 128 MiB
  buffer before each sample.
- **CPU.** On Linux `--cpu N` pins every process to one core with taskset.
  macOS cannot pin threads to a core; run there with nothing else heavy
  running, and compare repeated runs. Results files record the date, kernel,
  pinning and compiler.

## Files

| File | Role |
|---|---|
| run.sh | builds every variant and runs the sweep, appending RESULT lines |
| capture.sh | validates each benchmark process result and rejects failed or incomplete sweeps |
| table.py | median / MAD / GB/s tables in markdown from a results file |
| fetch.sh, SHA256SUMS | pinned downloads |
| gen_small.py | small.ndjson |
| bench_iron.iron | the Iron side |
| bench_ref.cpp | simdjson, yyjson and RapidJSON |

To isolate filling loads from JSON tape building, compile
`bench/json/load_or.iron` with `ironc build --release` and pass a corpus
path to the resulting binary. Each of 50 samples times 32 complete scans,
after five warmups. Divide 32 times the input length by the median
nanoseconds to get GB/s. The final checksum must match between builds.

To measure structural classification in isolation, compile `bench/json/bench_iron.iron`
with `ironc build --release` and run `./bench_iron structurals twitter.json 5 50`.
The timed operation counts both string quotes, punctuation outside strings and
the start of each number or literal. The harness validates the corpus once
before timing. Use the `validate` mode for the public strict validator, which
also checks nesting, literal and number syntax, numeric range, string escapes
and UTF-8.
