# compile-scale: how long a large project takes to check, build and test

The project is generated: 3, 10 or 50 packages in a chain, 206, 35,661 or
1,044,881 lines, with the shape of the projects Blood's `gen_matrix.py` writes
for Blood, Cargo and Go. The Iron project has a line for each line of theirs
and prints the same checksum, which `measure.py` checks after every edit.

```sh
python3 gen_iron.py --scale medium --out /tmp/project       # only the project
python3 measure.py --iron build/iron --scale medium --work /tmp/scale
python3 measure.py --iron build/iron --blood ~/bin/blood --arms iron,blood,cargo,go \
    --blood-benchmarks ~/blood-benchmarks --scale medium --work /tmp/scale --out table.json
```

`--blood-benchmarks` is a checkout of `anomalyco/blood-benchmarks`; its
generator and its edits are used for the other arms and are not copied here.

## The rows

| Row | Before it | What is timed |
|---|---|---|
| `cold_build_dev` | no caches | a development build (`iron build --dev`) |
| `cold_build_release` | no caches | a release build (`iron build --release`) |
| `body_leaf_check` | checked | a constant in a private function of the last package, then a check |
| `body_mid_check` | checked | the same in the middle package |
| `sig_mid_break_check` | checked | a function of the middle package returns another type and its caller does not follow: the check has to fail there |
| `body_leaf_build` | built | the edit in the last package, then a development build |
| `body_mid_build` | built | the edit in the middle package, then a development build |
| `body_leaf_test_one` | one test run | the edit in the last package, then one test |
| `test_unchanged` | tested | every test, with nothing changed |

## How Iron says it

Iron has no dependencies between packages. The packages are vendored libraries
(`vendor/pkg_NN/`) that share one namespace with the program, so every name
carries its package, and only the calls say that one uses another. `iron`
gives all files to the compiler as one text.

## What to know when reading the numbers

- The development builds and the tests of Iron are made with `--dev`, which
  compiles the C without optimization, as the other three do. A build without
  a flag is optimized (`-O3`); `measure.py --default-build` measures that one
  instead. A table has to say which of the two it shows, and `--out` records
  the command of each row.
- A cold build of Iron compiles its runtime too, about 5 s of processor time
  whatever the size. Cargo and Blood bring their standard library compiled; Go
  compiles its own.
- `peak_mb` is of the largest process, not the sum.
- Blood asks for a load of 0.42 or less. `measure.py` prints the load and
  leaves the judgement to the reader: only a table of one session on one quiet
  machine compares two languages.
