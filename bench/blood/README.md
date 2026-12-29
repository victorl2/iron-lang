# Iron against Blood's own benchmarks

[Blood](https://blood-lang.org) is a systems language that publishes
benchmarks of its standard library and tools. These are the ones it features
most, with an Iron program for each: the same input, the same work, one
thread, and the same bytes printed. The figures are the receipts in
`results/`, [METHOD.md](METHOD.md) says how they are taken, and
[RESULTS.md](RESULTS.md) has the notes of earlier runs.

```sh
IRONC=build/ironc BLOOD=/path/to/blood bench/blood/run.sh            # everything
bench/blood/run.sh --only log- --runs 31                             # some cases
```

`run.sh` downloads the inputs and the sources of Blood's benchmarks into
`$BLOOD_BENCH_DIR` (default `~/.cache/iron-blood-bench`), checks them against
`SHA256SUMS`, builds every program, and measures. It runs on macOS arm64 and
Linux x86-64 and needs Iron's toolchain, Python 3, git, curl, unzip and cargo
(for the csv suite). It is run by hand and is not a test.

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
| json filter and json stream, other ways to read | the same | `json_filter_modes.iron`, `json_stream_modes.iron`: `lent` (`JsonReader.parse`, keys and strings lent), `stream` (`JsonReader.stream`), `stream-lent` (both), `doc` (`JsonDoc.vector` and its tree). No suite of `suites.py`: run by hand, `bin/iron_json_filter_modes MODE FILE` and `bin/iron_json_stream_modes MODE FILE PASSES` |
| floats | `benches/float-url/float`: the 111126 numbers of canada.txt, 20 passes | `floats.iron`, `String.to_float` |
| inflate, deflate | `benches/zlib`: the twelve files of the Silesia corpus in memory | `gzip_files.iron`, `Gzip` |
| csv | `benches/csv`: five files of 48 MiB read 10 times, every field hashed (`fold_all`, without lines in its errors), and `bcsv count`, against csv-core 0.1.13 and the csv crate 1.4.0 | `csv_fold.iron`, `CsvReader.fold`; `csv_count.iron`, `CsvReader.count` |

Blood's programs are built from its sources, unchanged but for csv, with the flags of its
own runs. Iron's are built with `ironc build --release` and written the plain
way, with the standard library where it has the piece.

## Where the two sides are not the same thing

- **`bgrep` and `bjq` are general tools**: they read a pattern or a filter
  and work it out when they start. Iron has no regular expressions and no jq,
  so its programs do that one search or filter. This favours Iron. The rows
  "Blood same program" are the Iron programs written in Blood
  ([blood/main.blood](blood/main.blood)) with the same steps, the same reads
  of 256 KiB and its standard library: that row is the fair one.
- **zlib and gzip.** Blood's benchmark uses the zlib container, which Iron's
  `compress` module does not have. Both hold the same deflate data; gzip ends
  with a CRC-32 instead of an Adler-32. "Blood gzip" reads the same archives
  as Iron with `std.compress.gzip`. The archives are Iron's own (68.22 MB,
  and 66.78 MB with the encoder of #3279) for the gzip rows and libdeflate's
  (67.51 MB) for the zlib rows.
- **The output buffer.** Blood's driver decompresses into one buffer that it
  keeps; `Gzip.decompress` returns a new String each time.
- **Floats.** `to_float` works on a String, so Iron's program splits the file
  into Strings once and parses those in every pass. Blood's keeps one buffer
  and views of it. The time of both includes reading the file once.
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
- **json stream** is mostly the hash of the strings on gsoc-2018, for every
  program, so the ratio there says little about JSON.

- **What the work is written in.** Blood's reader is written in Blood. The
  steps of Iron's readers are C in the runtime (`src/stdlib/iron_json_reader.h`,
  `src/stdlib/iron_json_stream.h`), and so is `String.to_float`; only the check
  that `JsonReader.parse` makes first is Iron. RESULTS.md says for each JSON
  row which it is. Only a row whose work is done by safe Iron says something
  about the language; the others say what a program that uses the library
  gets. The mode `doc` is there for that: its scan is Iron.

Blood's JPEG decoder and the size of its WebAssembly output, two other
published figures, are left out: Iron's standard library has no JPEG decoder,
and the two web targets do not produce the same kind of module.

## Files

`suites.py` lists the programs and the commands of every suite; `capture.py`
runs them and prints the tables or writes the receipts; `stats.py` and
`gates.py` hold what it computes, and `validate_receipts.py` checks it.
`gen_corpus.py` writes the log and the records of Blood's command-line suite
(`cli-suite-corpus-v3`), byte for byte.
