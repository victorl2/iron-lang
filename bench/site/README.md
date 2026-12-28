# Homepage benchmarks

The benchmark section of the site is made from the receipts of the benchmark
suites when the site is built. [export.py](export.py) reads Iron and its
references from them, one receipt for each suite and machine: the newest
publishable one, or the newest exploratory one while there is none. No number
on the page is written by hand.

```sh
python3 bench/site/export.py             # what the page gets
cd docs/site && npm run build
```

The build stops when the first view of the section shows a ratio, a time, a
machine or any other number that is not in the receipt, or when a name that is
kept off the site is in a built file. `node scripts/hydration_check.mjs dist`
checks every other view, with each suite, workload and reference chosen.

## Reproduce a run

```sh
IRONC=build/ironc BLOOD=/path/to/blood bench/blood/run.sh --out /tmp/receipts
python3 bench/site/export.py /tmp/receipts
```

That fetches the inputs and the references by checksum, builds every program,
checks that all print the same bytes, and measures. [METHOD.md](../blood/METHOD.md)
says how, what makes a run publishable, and what a tier is.

## What the section says

- The speed is the median time of the reference divided by that of Iron. Below
  1, Iron is slower, and the page says so.
- Each row says what its work is written in, and its tier. Workloads whose work
  is C of Iron's standard library are a group of their own, after those in Iron.
- Every workload names its machine. Two machines are never in one comparison.
- `benchmarks.json`, linked from the section, holds every sample.

## The programs of the first homepage

The page showed another set of workloads before, measured with
`measure.py` and the programs here. They can still be run. The December 28,
2026 UTC run used an Apple M5 (arm64), macOS 26.5.1, Python 3.11.17
and [Iron 9.0.0-alpha](https://github.com/victorl2/iron-lang/releases/tag/v9.0.0-alpha).
Iron programs used `ironc build --release`. C and C++ used Iron's Clang 23.1.2
(bundle 2) with `-O3` and the system SDK. The Rust program used rustc 1.99.0
and the Cargo release profile. The jq binary was the official macOS arm64 build.
The ripgrep executable reported revision `669cb4c755`.

| Reference | Work |
| --- | --- |
| [simdjson 5.6.0](https://github.com/simdjson/simdjson/releases/tag/v5.6.0) | DOM for parsing, writing and visiting. On-Demand for visiting and filtering |
| [yyjson 0.13.0](https://github.com/ibireme/yyjson/releases/tag/0.13.0) | Reading, writing and visiting |
| [RapidJSON 297637b](https://github.com/Tencent/rapidjson/tree/297637bc0a0f00dc504dbc1a47ebdaa577f8ae19) | Reading, writing and visiting with full-precision parsing and UTF-8 validation |
| [jq 1.8.2](https://github.com/jqlang/jq/releases/tag/jq-1.8.2) | Filtering JSON with a query supplied at launch |
| [memchr 2.8.4](https://docs.rs/memchr/2.8.4/memchr/memmem/fn.find_iter.html) | Non-overlapping byte search in Rust |
| [ripgrep 16.0.0](https://github.com/BurntSushi/ripgrep/releases/tag/16.0.0) | Fixed-string search with `--count-matches` |

Run from a checkout containing the release commit. Use the release compiler
with its LLVM bundle, a system SDK, Cargo, Python 3, curl, jq and ripgrep.
The preparation step downloads the pinned inputs and libraries into a new
directory, verifies [their SHA-256 hashes](SHA256SUMS), then builds the programs.

```sh
scratch=$(mktemp -d)
bash bench/site/prepare.sh "$scratch/run" /path/to/ironc
python3 bench/site/measure.py "$scratch/run" --out "$scratch/samples.csv"
```

The runner accepts `--jq /path/to/jq` and `--rg /path/to/rg`. It refuses to
overwrite an existing output. Expect timings to vary with compiler builds,
CPU scheduling, power state and the file cache. Leave the machine idle.

### In-memory JSON

The [release harness](https://github.com/victorl2/iron-lang/tree/v9.0.0-alpha/bench/json)
runs unmodified against four documents from
[simdjson-data](https://github.com/simdjson/simdjson-data/tree/4197c425e857f0ec38e89822fdd0bd9ea21f4daf/jsonexamples).
Each operation uses the same input for all implementations.

- **Parse** builds a tree. Iron calls `Json.parse`. simdjson reuses its DOM
  parser and receives a padded input. The harness includes disposal of newly
  created values. On-Demand defers parsing, so it appears only in workloads
  that consume data.
- **Write** serializes an already parsed tree to compact JSON. Each library
  receives its own representation. simdjson uses `minify` on a DOM.
  Different writers can emit different spellings of the same number.
- **Walk** includes parsing and visits every key and value. All implementations
  must return the same traversal checksum for each document.

Each round starts a fresh process per implementation and rotates which one
runs first. After five untimed operations per process, the harness records
4 × 25 samples for parse and write or 5 × 20 for walk. Startup and disk I/O
are outside these timers. The release clocks have different resolutions.

### End-to-end commands

Each program reads the same cached file. Wall time includes starting the
process, reading input and capturing stdout. The order rotates across six
warmups and 30 measured invocations per program. Every invocation must produce
the exact output computed independently by the generator.

- **Filter** uses the release account generator with seed 7, 35,000 rows and
  15,154,510 bytes. Print each active user's email if their score is at least
  0.9, preserving order. The output is 53,180 bytes. [Iron](filter.iron)
  builds the full tree. [C++](filter.cpp) uses simdjson On-Demand and skips
  unused fields. jq interprets the equivalent filter.
- **Search** counts non-overlapping occurrences of the literal `status=503 `
  including the trailing space. A generated 500,000-line log contains 5,155
  matches in 53,000,000 bytes. [Iron](count.iron) loads a string and calls
  `count`. [Rust](memchr/count.rs) loads bytes and calls `memmem::find_iter`.
  ripgrep chooses its own file-reading strategy.

```sh
jq -r '.[] | select(.active and .score >= 0.9) | .email' "$scratch/run/accounts.json"
rg --no-config --count-matches -F 'status=503 ' "$scratch/run/access.log"
```
