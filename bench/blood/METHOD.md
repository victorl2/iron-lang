# How the numbers are taken

Blood publishes its method in `METHODOLOGY.md` of its benchmark repository.
The receipts here follow it, so that the numbers of the two can be set side by
side. Where they do not follow it, the last section says so.

```sh
IRONC=build/ironc BLOOD=/path/to/blood bench/blood/run.sh --suite json          # a table
bench/blood/run.sh --out bench/blood/results                                    # receipts
bench/blood/run.sh --out bench/blood/results --publishable                      # macOS
bench/blood/run.sh --out bench/blood/results --publishable --pin 2              # Linux
```

## A session

- **Everything together.** Iron, Blood and the reference are built for the same
  processor model (one exception, below) and measured in one session on one machine. A ratio never
  has its two sides from two sessions.
- **Parity first.** Every program runs once before anything is timed and has to
  print the same bytes. Every timed run is checked against that digest. For
  compression this says only that each program read all input: `build.sh`
  decompresses the archives with another library, and the receipt holds their
  size (`coded_bytes`), because a compressor can be faster by packing less.
- **In turn.** After 3 rounds of warm-up come at least 10 rounds, in the order
  A B C, C B A, A B C, so that a slow moment falls on all programs.
- **What is noted.** Of every run: wall time, processor time, peak memory,
  instructions and cycles. Of every program: version, compiler, flags, target
  processor, allocator, stripped size and digest of the binary. Of the session:
  processor, system, load, other work on the machine, pinning.
- **Ratios.** The median of the reference divided by the median of the program:
  above 1, the program is faster. The interval is the 95 % bootstrap interval
  of the ratios of the same round. When it holds 1 the verdict is
  "inconclusive", which is neither a tie nor a win.
- **Tiers.** `strict-1to1`, `idiomatic-safe` (no unsafe and no foreign code in
  the timed work) and `unchecked`. They are of the code that does the work, not
  of the program that calls it: see the next section. A comparison says with
  `same_tier` whether both sides are in one.

## What the work is written in

Blood's codecs are written in safe Blood. A row counts as `idiomatic-safe` for
Iron only when the code that does its work is safe Iron. `hot_path` of every
result says what it is, with the files:

| `written_in` | The work is in | Tier |
|---|---|---|
| `iron-safe` | Iron without unchecked constructs | `idiomatic-safe` |
| `iron-unchecked` | Iron with them | `unchecked` |
| `runtime-c` | C of Iron's runtime or standard library, wholly or partly | `unchecked` |

It is decided from the source of the functions a profile of the program shows,
and kept in `HOT_PATHS` of `suites.py`. System calls and the C library's copy
and compare of memory do not count, on any side. The validator refuses an Iron
row under `idiomatic-safe` whose hot path is anything else, and one that names a
C file and does not say `runtime-c`.

These rows are `iron-safe` today:

| Workload | Where the time goes |
|---|---|
| `log-regex` | the search of the `regex` module (`regex_search.iron`), and the ends of a line in the program |
| `log-count` | the search, in the program (`log_search.iron`). Reading a file does not go through its bytes |
| `floats-canada` | `String.to_float` (`float_text.iron`) |
| `csv` | the reader (`csv.iron`); the file is mapped |
| `lz4`, `zlib` | the codecs and the checksums (`compress.iron`) |
| `image` | the filters and the CRC of PNG (`image_png.iron`, `image.iron`), JPEG (`image_jpeg.iron`) and WebP (`image_webp.iron`) |
| `stream-canada`, `typed-canada` | the steps of the reader and the numbers (`json.iron`, `kernels/json.iron`, `float_text.iron`): the document has next to no strings |
| `1brc-*` | the program itself; the file is mapped (`iron_io_map.h`) |

The receipts of a version before one of these was in Iron say `runtime-c` for
it, which was true then. The others are `runtime-c`:

| Workload | Where the time goes |
|---|---|
| `json-filter`, and `stream-*` and `typed-*` but for canada | a String for each key and each string that is read is made in C (`iron_json.c`), 2 to 11 % of the samples on an arm64 Mac. The rest is Iron: the steps of the reader, the check of the text, the numbers, and on gsoc-2018 the hash, in the program |
| `sched-*` | starting, waking and awaiting tasks, channels and locks (`iron_threads.c`); the tasks themselves are Iron |

The rows that are `runtime-c` say how fast a program of a user is. They are not evidence of what
code written in Iron does, and are not to be the headline of their suite.

## Publishable or exploratory

A receipt is `publishable` when every gate holds, and `exploratory` otherwise.
`capture.py` decides it, and `validate_receipts.py` decides it again.

| Gate | Linux x86-64 | macOS arm64 |
|---|---|---|
| Same output, order A B B A, 10 rounds or more, one session at a time | yes | yes |
| Instructions and cycles counted | yes | yes |
| One-minute load before each workload | 0.5 or less | 0.5 or less |
| Processors busy with anything else during a workload | 0.5 or less | 0.5 or less |
| Pinned to one processor | yes | not possible |
| Cycles on the performance cores, every run | | 95 % or more |
| Mains power | | yes |

A container usually refuses the counters: on Linux the session has to run
where `perf stat -e instructions:u true` works.

macOS has no way to pin a process. The kernel does count the cycles of a
process on each kind of core, so a run that was moved to an efficiency core
shows and fails the gate.

Instructions and cycles are of user mode on Linux and of user and kernel mode
together on macOS, where the kernel keeps one count per process. They compare
the programs of one receipt, not two receipts of different systems.

## The scheduler suite

Its programs use eight threads and print their own time, from the first task
to the last, with the number of operations and a checksum. So `threads.py`
runs them and not `bbench`, which pins a program to one processor and compares
every byte: it checks that all programs did the same operations with the same
checksum, in every run, and takes the time they print. The order, the warm-up
and the rounds are those of the other suites. The instructions and cycles are
of the whole process with all its threads, on both kinds of cores where the
processor has two. `p99` is what the workload measures one by one: how late a
task woke, or how long a submit took.

There is no receipt of this suite or of the next yet: the gate "pinned to one
processor" has no counterpart for eight threads. A table is indicative, and on a machine with
other work the times say little; the instructions are steadier.

## The one billion row challenge

The rows are those of Blood's generator, which `build.sh` builds and runs:
413 stations, 10 million rows (138 MB, checked with a SHA-256) and, with
`ONE_BILLION=1`, one billion (13.8 GB; Blood's expected answer is compared).
Without that file its workload is left out.

`threads.py` runs these programs as well. They print the answer, every byte
of which has to agree, and the time is that of the whole process. The file is
read once before each run, so that it comes from memory. Blood's program and
its C program start a thread for each processor there is, on Blood's own
machine eight. Here every program is given eight processors, one of each
core, or one for the row with one thread.

Two C programs are beside Iron. The first is the one Blood compares itself
with. The second is the fastest found that holds for every file of the
challenge's rules, 10,000 names of up to 100 bytes. (It prints a mean just
below zero as `-0.0`, where the challenge's own program prints `0.0`; no mean
of these files is one.) Faster ones
hold only for the names of the usual file or for names of a few bytes, and are
left out. It is changed in one line: it hands its memory back in the process
that is measured, where it leaves that to one that outlives the answer.

Iron's program holds for every such file too, and checks every row: any other
line ends it with status 2.

## The connection suite

`connections.py --bin $BLOOD_BENCH_DIR/bin` measures it, on Linux. A sample is
a server and a client, and one of them is the program that is measured; the
other is always the C program. It counts only when all the connections were
open at the same moment on both sides, none failed and the checksum of the
exchanges is that of the others. A program with a sample that does not count
is left out of the row. The rows, the shards (2 for 10,000 connections, 8 for
100,000) and the time limits are Blood's.

What the machine has to allow: more open files than connections in each
process (`ulimit -n`); 100,000 connections need more local ports than one
address has, so the shards listen on 127.0.0.1 to 127.0.0.8; the queue of a
listener is as long as `net.core.somaxconn`, and when it overflows a
connection is lost, which happens to the C server too. Go reads that number
from `/proc` and takes 128 where the file is hidden, as in some containers;
its servers then lose connections and have no figures.

Most of the processor time is the kernel's, so the times of the programs are
close; the instructions and cycles are of user mode. There is no receipt of
this suite yet, for the reason above.

## Receipts

`results/<iron version>/<suite>.<system>-<architecture>.json`, in the shape of
`receipt.schema.json`. A receipt keeps every sample, and its medians,
intervals, ratios and gates are computed from them. `validate_receipts.py`
computes them again; the test `test_blood_receipts` runs it, and measures
nothing. A publishable receipt is not changed afterwards: a new measurement is
of a new version.

## What drives the programs

On Linux it is `bbench`, Blood's own runner, built from its sources at the
version of the compiler. It runs any command, so it needed no change for Iron.
On macOS `bbench` has neither counters nor pinning, and `sampler_macos.c` takes
its place, with the same order, warm-up and parity.

## Differences from Blood's method

- **The load during a run.** `bbench` asks for a one-minute load of 0.5 or less
  all through, and the benchmark itself is one unit of that load after a
  minute. Here the load has to be 0.5 or less before each workload, and during
  it the processor time of everything else is measured, which has to be at
  most half a processor. `bbench` gets 1.5 as its limit, and so calls its own
  report exploratory; the tier of the receipt is that of the table above.
- **macOS.** Blood's published receipts are of a virtual machine with Linux.
- **The interval** has 2000 resamples, not 4000.
- **Output to a pipe**, read to its end, not to `/dev/null`, which some tools
  detect and then stop at the first match.
- **The references are compiled by clang 23**, the one that compiles Iron's
  programs. ripgrep and jq are the binaries of their releases, whose target
  processor their authors chose; the receipt has no `cpu_target` for them.
- **No A/A control runs yet**, and only the wall time has an interval.
- **Programs that are not the same thing** on both sides are listed in
  [README.md](README.md) and as `caveats` in the receipts.
