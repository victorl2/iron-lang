# Iron against Blood's own benchmarks: results

Measured 2026-12-27 on an Apple M5 (macOS 26.5, 32 GB), a desktop in use with
a load of 3 to 12, not a quiet machine. Blood 0.0.25 (sources at 427981f4,
benchmarks at 0e90979c). "Released" is Iron 9.0.0-alpha.dev.195 (8ac5b547).
"With fixes" is the same compiler with the runtime files of #3287 (character
count), #3288 (`String.to_float`) and #3289 (gzip CRC-32), which were not merged
at this time. ripgrep 14.1.1, jq 1.7.1, libdeflate 1.27, fast_float 9.0.1.

21 runs of each program after 2 warm-ups, taken in turn, from a warm file
cache; 15 after 1 for the Silesia rows. Every program of a case printed the
same bytes. For deflate that says only that each compressed all input: the
archives were checked by decompressing them, and their sizes are below.

```sh
IRONC=build/ironc BLOOD=/path/to/blood bench/blood/run.sh
```

## Summary

Wall time, median in ms. The ratio is Blood / Iron: above 1, Iron is faster.
A difference smaller than the noise is a tie. Blood's column is the fastest
of its programs for the case.

| Case | Blood | Iron released | Iron with fixes | Ratio released | Ratio with fixes | Faster |
|---|---:|---:|---:|---:|---:|---|
| log regex | 13.04 (bgrep) | 33.92 | 22.29 | 0.38 | 0.59 | Blood |
| log regex, same program | 21.69 (same program) | 33.92 | 22.29 | 0.64 | 0.97 | tie |
| log count | 6.02 (bgrep) | 17.31 | 5.90 | 0.35 | 1.02 | tie |
| log count, same program | 5.74 (same program) | 17.31 | 5.90 | 0.33 | 0.97 | tie |
| json filter | 14.99 (bjq) | 63.95 | 60.51 | 0.23 | 0.25 | Blood |
| json filter, same program | 18.10 (same program) | 63.95 | 60.51 | 0.28 | 0.30 | Blood |
| json stream gsoc-2018 | 58.71 (pull thin) | 80.57 | 79.71 | 0.73 | 0.74 | Blood |
| json stream twitter | 30.59 (pull thin) | 68.74 | 68.64 | 0.44 | 0.45 | Blood |
| json stream citm_catalog | 22.35 (pull thin) | 37.17 | 36.91 | 0.60 | 0.61 | Blood |
| json stream canada | 27.59 (pull thin) | 67.73 | 67.12 | 0.41 | 0.41 | Blood |
| floats canada | 18.78 (thin) | 67.10 | 34.34 | 0.28 | 0.55 | Blood |
| inflate silesia x3 | 525.47 (gzip) | 2674.94 | 1547.50 | 0.20 | 0.34 | Blood |
| deflate silesia level 6 | 865.33 (zlib) | 4408.79 | 4030.44 | 0.20 | 0.21 | Blood |

With the fixes Iron ties `bgrep` on the count of a word, ties the same program
in Blood on both searches of the log, and is slower than Blood everywhere
else: 1.4 to 4.7 times. It is faster than ripgrep on both searches and than jq
on the filter, with programs that do only the one job.

## After the work on JSON and floats

Measured later on 2026-12-27 on the same Apple M5 (macOS 26.5) with a load of 8.8:
Iron at 93308384 with #3287 (character count), #3288 and #3328
(`String.to_float`), #3330 (calls of library natives) and #3331 (`JsonReader`
reads the text). 21 runs after 2 warm-ups, the programs unchanged, the same
output.

| Case | Blood ms | Iron ms | Ratio | Faster | Blood M instr | Iron M instr | Blood M cycles | Iron M cycles | Iron peak MB |
|---|---:|---:|---:|---|---:|---:|---:|---:|---:|
| json filter | 15.09 (bjq) | 21.20 | 0.71 | Blood | 226.9 | 408.6 | 63.2 | 91.3 | 17.1 |
| json filter, same program | 18.43 | 21.20 | 0.87 | Blood | 281.2 | 408.6 | 80.5 | 91.3 | 17.1 |
| json stream gsoc-2018 | 59.36 | 74.79 | 0.79 | Blood | 493.9 | 775.7 | 250.8 | 314.3 | 5.6 |
| json stream twitter | 33.22 | 50.31 | 0.66 | Blood | 490.7 | 812.0 | 137.4 | 206.4 | 2.7 |
| json stream citm_catalog | 24.61 | 31.12 | 0.79 | Blood | 353.3 | 614.3 | 94.5 | 119.5 | 3.8 |
| json stream canada | 30.00 | 48.76 | 0.62 | Blood | 660.2 | 1337.5 | 118.7 | 190.4 | 4.1 |
| floats canada | 20.76 | 21.35 | 0.97 | tie | 404.3 | 477.0 | 80.1 | 81.4 | 9.7 |

Each change alone and together, median ms of 9 runs in one session. "Before"
is Iron with #3288:

| Case | Before | #3328 | #3330 | #3331 | #3330 and #3331 | all |
|---|---:|---:|---:|---:|---:|---:|
| json filter | 65.8 | 66.3 | 65.9 | 26.9 | 24.8 | 21.2 |
| json stream gsoc-2018 | 82.5 | 82.6 | 81.7 | 80.4 | 76.9 | 73.5 |
| json stream twitter | 70.2 | 69.7 | 66.8 | 51.6 | 45.9 | 46.4 |
| json stream citm_catalog | 37.5 | 37.2 | 35.7 | 34.2 | 28.7 | 29.1 |
| json stream canada | 67.6 | 67.6 | 66.9 | 60.7 | 44.8 | 44.0 |
| floats canada | 34.1 | 22.4 | 34.0 | 22.6 | 22.6 | 19.3 |

#3331 is built on #3328, so its columns include it. "All" adds #3287 and comes
from another session of 11 runs at a load of 3.3, which is why it differs from
the first table. The last step of the floats row appears only with #3287;
#3330 does not change that row.

What was left then:

- The check of the whole document before the first read: 6 ms of gsoc-2018,
  7.6 of twitter, 5.1 of citm_catalog and 18.2 of canada (timed on its own),
  and about a fifth of the instructions of the filter (counted on x86-64). Blood checks as it reads. Iron offers that too
  since #3332: the next section.
- gsoc-2018 is mostly the FNV-1a hash of the driver, one byte after another in
  both programs: 59 MB at 4 cycles a byte are about 236 M cycles, of Blood's
  251 M.
- A String of its own for every key and every string that is read, and the
  steps of the reader: a call for each.

## The other ways to read JSON

Measured 2026-12-28 on the same Apple M5 (macOS 26.5) with a load of 1.5 to
1.9, 21 runs of each program after 2 warm-ups, taken in turn, the same output
from every program of a case. Iron at 4431102a with #3313, #3328, #3330, #3331
and the work of #3332: a number is read once, a short String is copied
without a call, `JsonReader.stream` checks the text while it is read, and
`key_bytes()` and `string_bytes()` lend text instead of copying it. Median
wall time in ms; Blood's column is its fastest program.

| Case | Blood | parse | parse, lent | stream | stream, lent | doc | Blood / stream, lent | Faster |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| json filter | 14.14 (bjq) | 20.12 | 19.97 | 16.68 | 15.18 | 67.47 | 0.93 | Blood |
| json filter, same program | 17.26 | 20.12 | 19.97 | 16.68 | 15.18 | 67.47 | 1.14 | Iron |
| json stream gsoc-2018 | 55.19 | 70.22 | 66.37 | 65.85 | 61.99 | 90.53 | 0.89 | Blood |
| json stream twitter | 29.73 | 43.19 | 37.01 | 40.93 | 34.34 | 97.13 | 0.87 | Blood |
| json stream citm_catalog | 22.09 | 26.09 | 25.30 | 22.12 | 21.47 | 77.74 | 1.03 | tie |
| json stream canada | 27.32 | 44.30 | 43.99 | 31.29 | 31.01 | 134.98 | 0.88 | Blood |

What does the work in each column. The loop over the document, the hash and
the comparison of keys are Iron in all of them, and no program here uses an
unchecked construct. The labels are those of #3371: only an `iron-safe` row
counts as idiomatic safe code, and none here is one.

| Column | Check of the text | Steps, keys and strings | Numbers | Hot path |
|---|---|---|---|---|
| parse; parse, lent | Iron: `src/stdlib/kernels/json.iron`, `Json.validate_with` in `json.iron` | runtime C: `src/stdlib/iron_json_reader.h` | runtime C: the same file and `src/runtime/iron_decimal.h` | `runtime-c` |
| stream; stream, lent | runtime C: `src/stdlib/iron_json_stream.h` | runtime C: the same file, and `iron_json_reader.h` for escapes | runtime C: `iron_json_stream.h` and `iron_decimal.h` | `runtime-c` |
| doc | Iron: `Json.scan_document` in `src/stdlib/json.iron`, with its kernels | Iron, except the copy of a string (`copy_string` in `src/stdlib/iron_json.c`) | Iron, except the rare number that needs more than 19 digits (`iron_json.c`) | `runtime-c`, for the String copies |
| floats canada, above | - | - | runtime C: `String.to_float`, `src/runtime/iron_string.c` and `iron_decimal.h` | `runtime-c` |

The way with the most Iron in it, `doc`, builds a tape and a tree of the whole document, which is another
job than reading it once, and takes 1.6 to 4.9 times as long. The check alone is no
reason for that: `Json.validate`, all Iron, takes 0.26 ms for gsoc-2018, 0.06
for twitter, 0.13 for citm_catalog, 0.58 for canada and 3.1 for the array of
the filter, where a stream that is only finished, all C, takes 0.62, 0.26,
0.61, 1.21 and 11.3 (median of 5 runs of 20 to 800 passes).

Where the rest of the time goes, from samples of `stream, lent`:

- gsoc-2018: about four fifths in the driver's walk, nearly all of it the
  FNV-1a hash.
- twitter: nearly half in the driver's walk, most of it the hash; the largest
  part of the rest finds the end of strings.
- canada: a third in the conversion of the numbers, the rest in the steps
  from one number to the next, each of which is a call into the runtime.

## All figures

Instructions and cycles are the median of 3 runs of `/usr/bin/time -l`, whole
process. "Noise" is the median absolute deviation of the wall times.

| Case | Program | Wall min | Wall median | Noise | CPU median | M instr | M cycles | Peak MB | Binary KB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| log regex | Blood bgrep | 12.37 | 13.04 | 3.6% | 12.14 | 185.5 | 50.2 | 5.6 | 3563 |
| log regex | Iron (released) | 33.05 | 33.92 | 1.7% | 33.28 | 664.4 | 144.6 | 2.3 | 481 |
| log regex | Iron (with fixes) | 21.58 | 22.29 | 2.3% | 21.68 | 325.9 | 95.7 | 2.3 | 481 |
| log regex | Blood same program | 21.15 | 21.69 | 1.1% | 21.17 | 364.1 | 94.7 | 2.0 | 318 |
| log regex | ripgrep | 30.47 | 31.74 | 3.0% | 31.01 | 324.8 | 130.4 | 5.0 | 4375 |
| log count | Blood bgrep | 5.67 | 6.02 | 3.1% | 5.51 | 66.1 | 26.0 | 3.9 | 3563 |
| log count | Iron (released) | 16.66 | 17.31 | 1.4% | 16.79 | 419.9 | 73.1 | 2.1 | 481 |
| log count | Iron (with fixes) | 5.40 | 5.90 | 3.8% | 5.38 | 81.4 | 22.7 | 2.1 | 481 |
| log count | Blood same program | 5.39 | 5.74 | 2.6% | 5.19 | 56.7 | 22.2 | 2.0 | 318 |
| log count | ripgrep | 6.25 | 6.62 | 3.0% | 6.15 | 102.5 | 25.8 | 4.3 | 4375 |
| json filter | Blood bjq | 14.53 | 14.99 | 0.6% | 14.28 | 225.6 | 60.3 | 18.3 | 3411 |
| json filter | Iron (released) | 62.28 | 63.95 | 0.9% | 62.68 | 1593.0 | 263.9 | 80.1 | 673 |
| json filter | Iron (with fixes) | 58.78 | 60.51 | 1.0% | 60.03 | 1491.5 | 249.8 | 80.1 | 673 |
| json filter | Blood same program | 17.89 | 18.10 | 0.7% | 17.40 | 280.5 | 74.0 | 17.0 | 318 |
| json filter | jq | 172.70 | 178.19 | 1.8% | 176.41 | 3802.7 | 764.1 | 162.7 | - |
| json stream gsoc-2018 | Blood pull thin | 58.44 | 58.71 | 0.3% | 58.15 | 493.7 | 248.1 | 5.2 | 797 |
| json stream gsoc-2018 | Blood pull release | 59.44 | 59.73 | 0.3% | 59.11 | 516.1 | 253.3 | 5.2 | 747 |
| json stream gsoc-2018 | Iron (released) | 79.97 | 80.57 | 0.5% | 80.05 | 1050.1 | 343.2 | 10.4 | 674 |
| json stream gsoc-2018 | Iron (with fixes) | 79.35 | 79.71 | 0.3% | 78.96 | 1028.1 | 342.2 | 10.4 | 674 |
| json stream twitter | Blood pull thin | 30.37 | 30.59 | 0.3% | 30.07 | 487.8 | 129.7 | 2.5 | 797 |
| json stream twitter | Blood pull release | 32.75 | 32.88 | 0.2% | 32.42 | 543.6 | 140.4 | 2.5 | 747 |
| json stream twitter | Iron (released) | 68.28 | 68.74 | 0.4% | 68.19 | 1628.1 | 297.1 | 4.4 | 674 |
| json stream twitter | Iron (with fixes) | 67.48 | 68.64 | 0.4% | 68.10 | 1624.7 | 293.3 | 4.3 | 674 |
| json stream citm_catalog | Blood pull thin | 21.94 | 22.35 | 0.8% | 21.89 | 353.4 | 94.3 | 3.6 | 797 |
| json stream citm_catalog | Blood pull release | 22.62 | 22.79 | 0.4% | 22.31 | 397.3 | 100.4 | 3.6 | 747 |
| json stream citm_catalog | Iron (released) | 36.47 | 37.17 | 0.6% | 36.66 | 1062.9 | 177.4 | 5.8 | 674 |
| json stream citm_catalog | Iron (with fixes) | 36.27 | 36.91 | 0.8% | 36.41 | 1047.3 | 154.9 | 5.8 | 674 |
| json stream canada | Blood pull thin | 26.92 | 27.59 | 1.2% | 27.04 | 659.9 | 116.1 | 4.1 | 797 |
| json stream canada | Blood pull release | 27.72 | 28.09 | 0.8% | 27.53 | 748.8 | 118.9 | 4.1 | 747 |
| json stream canada | Iron (released) | 65.57 | 67.73 | 2.1% | 67.07 | 1970.2 | 285.7 | 7.1 | 674 |
| json stream canada | Iron (with fixes) | 64.96 | 67.12 | 1.2% | 66.52 | 1955.3 | 286.4 | 7.1 | 674 |
| floats canada | Blood thin | 18.54 | 18.78 | 0.7% | 18.27 | 404.0 | 79.4 | 3.8 | 235 |
| floats canada | Blood release | 18.79 | 19.06 | 0.7% | 18.57 | 407.4 | 81.4 | 3.8 | 269 |
| floats canada | Iron (released) | 61.41 | 67.10 | 2.0% | 66.51 | 1739.6 | 275.5 | 9.7 | 464 |
| floats canada | Iron (with fixes) | 33.83 | 34.34 | 0.7% | 33.70 | 908.5 | 147.8 | 9.7 | 480 |
| floats canada | fast_float | 24.08 | 24.55 | 0.6% | 23.99 | 646.7 | 104.5 | 3.6 | 69 |
| inflate silesia x3 | Blood zlib | 541.42 | 553.28 | 2.1% | 548.26 | 6363.2 | 2400.2 | 349.1 | 401 |
| inflate silesia x3 | Blood gzip | 516.60 | 525.47 | 1.4% | 523.68 | 6099.0 | 2352.6 | 155.7 | 318 |
| inflate silesia x3 | Iron gzip (released) | 2642.10 | 2674.94 | 1.2% | 2668.35 | 15187.5 | 11620.7 | 487.3 | 1397 |
| inflate silesia x3 | Iron gzip (with fixes) | 1533.26 | 1547.50 | 0.9% | 1542.78 | 10866.9 | 6650.9 | 487.4 | 1414 |
| inflate silesia x3 | libdeflate zlib | 624.32 | 646.57 | 2.8% | 638.13 | 5657.7 | 2711.3 | 348.7 | 105 |
| deflate silesia level 6 | Blood zlib | 838.09 | 865.33 | 1.2% | 859.16 | 16457.7 | 3586.6 | 282.2 | 401 |
| deflate silesia level 6 | Iron gzip (released) | 4360.77 | 4408.79 | 0.4% | 4393.31 | 34596.5 | 18730.7 | 297.6 | 1397 |
| deflate silesia level 6 | Iron gzip (with fixes) | 3988.44 | 4030.44 | 0.9% | 4024.85 | 32574.5 | 17131.0 | 297.6 | 1414 |
| deflate silesia level 6 | libdeflate zlib | 1084.48 | 1103.44 | 1.6% | 1100.95 | 17618.2 | 4665.3 | 281.8 | 105 |

jq is the system's, linked to a shared library, so its size is left out.
Sizes at level 6: Iron 68.22 MB, Blood 66.79 MB, libdeflate 67.51 MB, of
211.94 MB.

## Inflate and deflate for whole buffers

Measured later the same day on the same Apple M5, 15 runs after 1 warm-up,
load 6 to 8. Iron is 9.0.0-alpha.dev.199 (93308384) with the runtime files of
the character count (#3287, #3322) and of the gzip decoder and encoder for
whole buffers (#3279). The gzip archives are the new encoder's. Iron's program
now keeps the sizes of the original files instead of their contents, as
Blood's does.

| Case | Blood | Iron with fixes above | Iron now | Ratio now | Faster |
|---|---:|---:|---:|---:|---|
| inflate silesia x3 | 549.08 (gzip) | 1547.50 | 564.01 | 0.97 | Blood |
| deflate silesia level 6 | 844.36 (zlib) | 4030.44 | 747.85 | 1.13 | Iron |

| Case | Program | Wall min | Wall median | Noise | CPU median | M instr | M cycles | Peak MB | Binary KB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| inflate silesia x3 | Blood zlib | 542.22 | 553.75 | 0.3% | 550.03 | 6334.7 | 2335.6 | 349.1 | 401 |
| inflate silesia x3 | Blood gzip | 538.45 | 549.08 | 0.5% | 546.58 | 6297.2 | 2324.2 | 154.8 | 318 |
| inflate silesia x3 | Iron gzip | 554.89 | 564.01 | 0.3% | 561.66 | 6017.5 | 2391.7 | 160.0 | 1431 |
| inflate silesia x3 | libdeflate zlib | 623.98 | 638.19 | 0.6% | 633.34 | 5659.6 | 2696.2 | 348.7 | 105 |
| deflate silesia level 6 | Blood zlib | 834.31 | 844.36 | 0.8% | 839.94 | 16441.5 | 3581.9 | 282.2 | 401 |
| deflate silesia level 6 | Iron gzip | 735.16 | 747.85 | 0.7% | 742.11 | 15062.4 | 3134.3 | 279.6 | 1431 |
| deflate silesia level 6 | libdeflate zlib | 1076.48 | 1090.98 | 0.5% | 1087.46 | 17610.3 | 4621.9 | 281.8 | 105 |

Sizes at level 6: Iron 66.78 MB (68.22 before), Blood 66.79 MB.

One pass of decompression takes the two about the same number of cycles. Iron
spends about 90 million more on reading the files, most of it on counting
their characters. About 850 million of either total is the digest that both
programs compute over the output.

### 2027-01-01, exploratory: levels 1, 6 and 9 on x86-64

Not receipts: a Linux x86-64 machine with a lot of other work. Programs of
`zlib_files.iron` built for x86-64-v3, Blood 0.0.25. Times are the processor
time in user space of the whole program over Silesia, 11 to 13 interleaved runs,
lower quartile. The ratio is Blood's over Iron's, above 1 where Iron is
faster; single runs differ by 5% to 10%, so a difference of 3% is not sure.
"Before" is main at 6643a62419.

| Case | Blood ms | Iron before ms | Iron now ms | Ratio now | Faster |
|---|---:|---:|---:|---:|---|
| deflate silesia level 1 | 524 | 643 | 624 | 0.84 | Blood |
| deflate silesia level 6 | 1651 | 1677 | 1620 | 1.02 | even |
| deflate silesia level 9 | 3537 | 2963 | 2861 | 1.24 | Iron |
| inflate silesia x3 | 710 | 752 | (not changed) | 0.94 | Blood |

Instructions in user space for each byte of input, counted by callgrind on
three pieces of 700 KB, without the start of the program and the reading:

| Level | Blood | Iron before | Iron now |
|---|---:|---:|---:|
| 1 | 27.5 | 42.6 | 38.8 |
| 6 | 100.2 | 117.3 | 106.9 |
| 9 | 175.6 | 143.2 | 132.6 |

Sizes in MB at levels 1, 6 and 9: Iron 73.71, 66.79, 66.11 (before: 73.96,
66.78, 66.10), Blood 73.42, 66.79, 65.15. So part of the lead at level 9 is
a search that looks at less.

About a third of the inflate row is the digest over 212 MB of output and the
start of the program, which cost both the same.

## Where the time goes

| Case | Cause | Issue |
|---|---|---|
| log count, log regex | every chunk read from a file had its characters counted a byte at a time | #3276, fixed by #3287 |
| log regex | `bgrep` looks for a rare literal of the pattern and reads lines only around a hit; the hand-written search reads every line. The same program in Blood takes as long as in Iron. Iron has no regular expressions | #3291 |
| json filter, json stream | `JsonReader` scans the document and copies every key and string before the first read; list pins in `skip`; digits read one at a time | #3280, fixed by #3331 |
| floats | the text was read twice, the second time by `strtod` | #3277, halved by #3288, a tie with #3328 and #3287 |
| inflate | the CRC-32 came from tables | #3278, fixed by #3289 |
| inflate, deflate | zlib's streaming decoder and match finder against ones written for whole buffers | #3279 |

## Blood's published figures

From its receipts for version 0.0.17 on a virtual machine with an AMD EPYC
9554P (x86-64-v3), beside the median here. Another processor and another
version, so the two columns are not expected to agree.

| Case | Published ms | Here ms |
|---|---:|---:|
| log regex, `bgrep` | 36.3 | 13.04 |
| log regex, ripgrep | 86.2 | 31.74 |
| log count, `bgrep` | 12.5 | 6.02 |
| log count, ripgrep | 15.1 | 6.62 |
| json filter, `bjq` | 26.8 | 14.99 |
| json stream gsoc-2018, thin | 17.6 | 58.71 |
| floats canada, thin | 29.7 | 18.78 |
| inflate silesia x3, zlib | 945.8 | 553.28 |
| deflate silesia level 6, zlib | 1826 | 865.33 |

The JSON row is not the same program. The receipt says that a private change
was applied to the driver and that each run printed 150 bytes. The public
driver prints 202, checksums among them, and hashes every key and string to
get them, 59 MB in the 20 passes. On Linux x86-64 (i7-13700K) it runs 359.2 M instructions where the receipt
has 142.8 M.

How many times as fast as the reference Blood is, published and here:

| Case | Reference | Published | Here |
|---|---|---:|---:|
| log regex | ripgrep | 2.37 | 2.43 |
| log count | ripgrep | 1.21 | 1.10 |
| floats canada | fast_float | 1.37 | 1.31 |
| inflate silesia x3 | libdeflate | 1.27 | 1.17 |
| deflate silesia level 6 | libdeflate | 1.38 | 1.28 |
| json filter | jq | 15 | 11.9 |

## Not measured

- Linux x86-64 beyond the instruction count above: the machine was too loaded
  for times. Blood's published builds are for x86-64-v3, and
  `ironc build --target-cpu=x86-64-v3` does not compile at this commit (#1991).
- The multi-threaded rows, the folder searches, the DOM modes, the other
  float inputs, and levels 1 and 9 of deflate.

## Log regex with the `regex` module

`log_search.iron slow` searches with the `regex` module, whose engine is safe
Iron (#3396), since these tables were made. Instructions in user space of the
whole process, counted by callgrind on Linux x86-64, built for x86-64-v3; the
output is the same:

| Program | M instr |
|---|---:|
| Iron, `regex` module | 129.0 |
| Blood bgrep | 167.6 |
| Iron, the search written by hand | 196.5 |
| ripgrep 16.0.0 | 283.6 |

These do not count the copy of the file in the kernel. `bgrep` maps the file
and has none, and is ahead in processor time with the system's part: 14.9 ms
against 17.6 ms (least of 25 runs on a machine with other work; #3610). The next
receipts have the times.
