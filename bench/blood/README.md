# Iron against Blood's own benchmarks

[Blood](https://blood-lang.org) is a systems language that publishes
benchmarks of its standard library and tools. These are the ones it features
most, with an Iron program for each: the same input, the same work, one
thread (up to eight for the scheduler and the one billion rows), and the same
bytes printed. The figures are the receipts in
`results/`, [METHOD.md](METHOD.md) says how they are taken, and
[RESULTS.md](RESULTS.md) has the notes of earlier runs.

```sh
IRONC=build/ironc BLOOD=/path/to/blood bench/blood/run.sh            # everything
bench/blood/run.sh --only log- --runs 31                             # some cases
```

`run.sh` downloads the inputs and the sources of Blood's benchmarks into
`$BLOOD_BENCH_DIR` (default `~/.cache/iron-blood-bench`), checks them against
`SHA256SUMS`, builds every program, and measures. It runs on macOS arm64 and
Linux x86-64 and needs Iron's toolchain, Python 3, git, curl, unzip, make,
cmake, cargo (for the csv suite) and, on x86-64, nasm. It is run by hand and
is not a test.

The Blood compiler is not downloaded. The figures are of version 0.0.25; its
installer takes `--version 0.0.25 --root DIR`. The archive for macOS arm64 has the
SHA-256
`d480f13c805a11a829297fd5dcc9cb0cef71fbcbbacae87725dd3edaabdbe566`, the one
for Linux x86-64
`0c5e90877eda2a174500dbe02f37b35b0c5e771a7e60919b3eb42cb517fd7e84`.

## Cases

| Case | Blood's side | Iron's side |
|---|---|---|
| log regex | `bgrep -j1 'svc-(0[0-9]\|1[0-5]).*ms=[89][0-9]{2}'` over a 50 MB log, lines to a pipe | `log_search.iron slow` |
| log count | `bgrep -j1 -c ERROR` over the same log | `log_search.iron count` |
| json filter | `bjq -r '.[] \| select(.status >= 500) \| .id'` on a 15 MB array | `json_filter.iron`, `JsonReader` |
| json stream | `benches/json`, mode `pull`: reads every value of a document and hashes every string, 20 to 80 passes | `json_stream.iron`, `JsonReader` |
| json typed | `benches/json`, mode `typed`: reads a document into objects with named fields and sums them, 20 to 80 passes | `json_typed.iron`, `Json.decode` |
| json filter and json stream, other ways to read | the same | `json_filter_modes.iron`, `json_stream_modes.iron`: `lent` (`JsonReader.parse`, keys and strings lent), `stream` (`JsonReader.stream`), `stream-lent` (both), `doc` (`JsonDoc.vector` and its tree). No suite of `suites.py`: run by hand, `bin/iron_json_filter_modes MODE FILE` and `bin/iron_json_stream_modes MODE FILE PASSES` |
| floats | `benches/float-url/float`: the 111126 numbers of canada.txt, 20 passes | `floats.iron`, `String.to_float` |
| inflate, deflate | `benches/zlib`: the twelve files of the Silesia corpus in memory | `zlib_files.iron`, `Zlib.compress_into` and `Zlib.decompress_into` |
| lz4 | `benches/lz4`: the same files as blocks and as frames, 2 to 10 passes, against liblz4 1.10.0 | `lz4_files.iron`, `Lz4.compress_block` and its companions |
| one billion rows | `benches/1brc`: the lowest, mean and highest temperature of each station of a file of lines, 10 million on one thread and on eight, and one billion on eight, against Blood's C program and the fastest C program | `one_billion_rows.iron`, `Simd`, `MappedFile`, `spawn` |
| png | `benches/image`: a photo and a screenshot of 3840 x 2160, read into RGBA 5 times and written once, against libpng 1.6.43 with zlib 1.3 | `image_files.iron`, `Png.decode_into` and `Png.encode` |
| jpeg | `benches/image`: the photo at quality 85 in 4:2:0 and 4:4:4, read into RGBA and written 10 times, against libjpeg-turbo 2.1.5.1 | `image_files.iron`, `Jpeg.decode_into` and `Jpeg.encode` |
| webp | `benches/image`: the photo as lossy WebP at quality 80, read into RGBA 5 times, and the screenshot as lossless WebP, read 10 times and written 5 times, against libwebp 1.3.2 | `image_files.iron`, `Webp.decode_into` and `Webp.encode_lossless` |
| connections | `benches/http-c10k`: 10,000 and 100,000 connections open at the same moment, HTTP/1.1 and WebSocket, server and client, against C with epoll, Rust and Go | `connections.iron`, `Net.poller` |
| scheduler | `benches/scheduler`, `s1` to `s6`, `r1` to `r4` and `steady`: tasks, trees of tasks, locks, channels, sockets and timers on eight threads, against Go, C with pthreads and Rust | `scheduler.iron`, `spawn`, `Pool`, `Channel`, `Mutex` |
| csv | `benches/csv`: five files of 48 MiB read 10 times, every field hashed (`fold_all`, without lines in its errors), and `bcsv count`, against csv-core 0.1.13 and the csv crate 1.4.0 | `csv_fold.iron`, `CsvReader.fold`; `csv_count.iron`, `CsvReader.count` |

Blood's programs are built from its sources, unchanged but for csv, with the flags of its
own runs. Iron's are built with `ironc build --release` and written the plain
way, with the standard library where it has the piece.

## Where the two sides are not the same thing

- **`bgrep` and `bjq` are general tools**: they read a pattern or a filter
  and work it out when they start. On "log regex" Iron's program does so too,
  with the `regex` module, for a pattern that is a constant and without other
  options. On "log count" and "json filter" its programs do that one search
  or filter, which favours Iron. The rows "Blood same program" are Iron
  programs written in Blood ([blood/main.blood](blood/main.blood)) with the
  same steps, the same reads of 256 KiB and its standard library: that row is
  the fair one. For "log regex" it is the search written by hand that Iron's
  program was before it used the module.
- **zlib.** The three programs do the same work: the files are read first,
  every output goes to one buffer of 64 MiB that they keep, decompression
  reads the streams that libdeflate wrote at level 6 and prints a digest of
  the first pass, compression reports the size. The sizes are not the same,
  since each encoder chooses its own matches. All of Iron's is Iron
  (`src/stdlib/compress.iron`). The row "Iron, Zlib in C" is the same program
  with `Zlib.compress` and `Zlib.decompress`, which return a new String each
  time and are C (`iron_compress_fast_*.h`); it is a control and not Iron's
  result.
- **lz4.** The three programs do the same work into one buffer that they
  keep, and all of Iron's is Iron (`src/stdlib/compress.iron`). Iron's blocks
  and frames are byte for byte those of `LZ4_compress_default` and of
  `LZ4F_compressFrame` with blocks of 4 MiB; `build.sh` compares them. The
  blocks of the C program, which goes through `LZ4_compress_fast_continue`,
  and of Blood are 176 bytes longer in all.
- **png.** Reading, the three programs write the same pixels into one buffer
  that they keep. Writing, each starts from RGBA that is opaque and writes RGB
  at its default (level 6); `build.sh` reads the three files with libpng and
  compares the pixels, and the sizes are in the receipt. Blood has the
  screenshot as PNG only in its table of sizes, not of times.
- **jpeg.** Iron reads the same pixels and writes the same files as
  libjpeg-turbo, byte for byte; `build.sh` compares them. Blood's own check
  allows its pixels and files to differ a little. It publishes times for 4:2:0
  only; the rows of 4:4:4 run its program on the file it has for that.
- **webp.** Iron reads the same pixels as libwebp, byte for byte. The lossless
  files are not the same: `build.sh` reads all three with libwebp and compares
  the pixels, and prints their sizes. The screenshot has five colours and rows
  that repeat, so it is written in a few thousand bytes, and the time is
  mostly that of looking at 33 MB of pixels.
- **Floats.** `to_float` works on a String, so Iron's program splits the file
  into Strings once and parses those in every pass. Blood's keeps one buffer
  and views of it. The time of both includes reading the file once.
- **One billion rows.** Every program maps the file into memory. Iron's
  (`MappedFile`) copies only the last bytes of the file, to where a load may
  reach past them. The suite runs on Linux.
- **csv.** The time is of the whole process: the file read or mapped once,
  then 10 passes. Blood's receipts time the passes alone. Its driver and the
  Rust ones print their own times, which `build.sh` takes out so that the
  outputs can be compared, and Blood's asks for the clock by a name that
  0.0.25 has not. Iron maps the file, the others read it. `fnv` and `sum`
  touch every byte in the program's own loop, which is most of their time.
  Iron's errors have the line and the column, Blood's `--lazy` ones the
  offset. In the rows of `count`, `bcsv` and the csv crate's program are
  general tools, Iron's program does one job, and all three count the
  records and take the columns from the header.
- **Scheduler.** The tasks of Go and Blood are not threads of the system, and
  Iron's are: a task that sleeps or waits for a channel has a thread of its
  own (`spawn`), as in the C program, and tasks that compute run on a `Pool`
  of eight workers. One task waits for the 256 connections of `r1` with a
  `NetPoller`. The parts of
  Blood's suite that limit a control group (`t1` to `t6`) are left out. The
  suite runs on Linux and also needs Go and cargo.
- **Connections.** All programs do the protocol themselves: the head of a
  request, the frames, masks, SHA-1 and Base64 of WebSocket. Iron's is one
  task with a `NetPoller` for each shard, the shape of the C and mio programs.
  Blood's is its `bench/concurrency-arena`, at the tag of the compiler, since
  the commit its published figures name is not public. The other end of every
  measurement is the C program. The suite runs on Linux and also needs Go and
  cargo.
- **json stream** is mostly the hash of the strings on gsoc-2018, for every
  program, so the ratio there says little about JSON.
- **json typed.** Iron and Blood make the objects of a document, with their
  lists, maps and strings. The reference, yyjson, parses a tree and takes the
  same fields from it, and leaves the strings where they are.

- **What the work is written in.** Blood's reader is written in Blood. The
  steps of Iron's readers, the check that `JsonReader.parse` makes first and
  `String.to_float` are Iron (`src/stdlib/json.iron`, `float_text.iron`). The
  String that a key or a string is copied into is still made in C
  (`src/stdlib/iron_json.c`), so a row is `runtime-c` unless its document has
  next to no strings; METHOD.md says which are. Only a row whose work is done
  by safe Iron says something about the language; the others say what a
  program that uses the library gets.

The size of Blood's WebAssembly output, another published figure, is left
out: the two web targets do not produce the same kind of module.

The reading cells of Blood's SQLite suite are measured on their own, against
SQLite: [sqlite/README.md](sqlite/README.md).

## Files

`suites.py` lists the programs and the commands of every suite; `capture.py`
runs them and prints the tables or writes the receipts, with `threads.py` for
the programs that use eight threads; `connections.py` runs the connection suite
on its own; `stats.py` and
`gates.py` hold what it computes, and `validate_receipts.py` checks it.
`gen_corpus.py` writes the log and the records of Blood's command-line suite
(`cli-suite-corpus-v3`), byte for byte.
