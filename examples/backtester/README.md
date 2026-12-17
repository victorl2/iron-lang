# Backtester

A small but complete backtester in one file: it loads bars from disk, runs
a moving-average strategy over them and writes the trades, the equity
curve and a summary.

```sh
iron build --release backtester.iron
./backtester gen  bars.csv 1000000        # a deterministic file of bars
./backtester pack bars.csv bars.bin       # the same bars as 48-byte records
./backtester run  bars.csv out            # out/trades.csv, out/equity.csv, out/summary.txt
./backtester run  bars.bin out 5 50       # binary input, other averages
```

What it shows:

- **Exact money.** Prices and cash are `Decimal` values with four places
  (`import decimal`). Text such as `100.0946` is parsed and printed
  without a `Float` in between, sums and products are exact, and the one
  result that is rounded says how: the commission is
  `value.div(Decimal.from_int(10000), 4, RoundingMode.Ceiling)`. Every
  operation that could exceed what a `Decimal` holds returns a `Result`,
  and `try` passes it up, so an order too large to compute ends the run
  with a message instead of a wrapped amount. A price with a fifth
  decimal is refused, not rounded.
- **The same bytes every time.** The output of a run depends only on its
  input: it is identical between runs, between a debug and a `--release`
  build, and between bars read as text and as binary records. The test
  `tests/integration/backtester_example.sh` holds the program to that.
- **Every failure is a value.** Reading and writing return a `Result`
  whose error is an `IOError`, so a missing file, a directory, a file
  without permission and a full disk (with the bytes that reached the
  file) are told apart. A field that is not a number is a `ParseError`:
  empty, the character that is wrong, or out of range. The loader returns
  `Result[[Bar], LoadError]`, where `LoadError` is the program's own enum
  holding the path, the line and the field. Each failure is reported on
  standard error with exit status 1 (`letter.csv:3: field 4 is not a
  number: character 3 of '2.x'`); nothing is ignored and nothing panics.
- **Parsing at speed.** The text is scanned once as bytes (`text.bytes()`),
  without a `String` per line; each price is handed to `Decimal.parse`.
  Binary records hold a price as its count of ticks, read with
  `load_u64_le_or` and `Decimal.from_scaled`.
- **Output of any size.** Text is built in a `StringBuilder` and appended
  to the file a megabyte at a time; a `Decimal` is written into it with
  `push_to`, without a `String` per number.

A limit of the example: it reads a file whole into one `String`, so the
input must fit in memory and be smaller than 4 GiB. `IO.read_range` reads
a file one piece at a time; the example does not use it yet.
