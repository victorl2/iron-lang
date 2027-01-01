# Iron against Blood's own benchmarks: results

## Every row, 2027-01-01

**Exploratory, not publishable.** An Apple M5 (macOS 26.5.1, 32 GB), a desktop
in use: nothing else was built or measured, but the load before a workload was
1.3 to 2.8 where a publishable receipt asks for 0.5, and the system and open
programs took 0.3 to 1.1 processors during one. In `stream-canada` and two
workloads of csv a run was partly on the efficiency cores. These are the baseline that
later changes are compared with, on arm64. They say nothing about x86-64,
where several rows are known to stand elsewhere.

Iron is main at 6643a624 (9.0.0-alpha.dev.673), a Release build of the
compiler. Blood is 0.0.25, the version of every table below, built from its
sources at 427981f4 with its benchmarks at 0e90979c. All programs are built
for apple-m1, Blood's default on a Mac; the kernels and the SQLite cells for
the machine itself (`native`). 15 rounds after 3 of warm-up, 24 for the
kernels and SQLite, in turn, every program with the same output. The receipts
are in `results/9.0.0-alpha.dev.673+g6643a624/`.

The bar is #3371's: a row counts as ahead when Iron is at least 20 % faster
than Blood, outside the noise, and the code that does the work is safe Iron.

| | Rows | Ahead 20 % | Ahead, thin | Level | Behind |
|---|---:|---:|---:|---:|---:|
| Suites with receipts, `iron-safe` | 44 | 5 | 17 | 9 | 13 |
| Suites with receipts, `runtime-c` | 6 | 0 | 0 | 0 | 6 |
| Kernels (the worse of the two pairs), `iron-safe` | 5 | 0 | 1 | 1 | 3 |
| compile-scale (the compiler, which is C) | 18 | 3 | 0 | 1 | 14 |

**The rows at the bar: `floats-canada`, `compress-9`, `lz4-block-compress`,
`lz4-frame-compress`, `webp-ui-encode`.** Two come with larger files than
Blood's: `compress-9` by 1.5 %, `webp-ui-encode` by 12 % (2,740 bytes against
2,436). Where the bar is read as 0.8 of Blood's time, a ratio of 1.25,
`floats-canada` (1.246) and `compress-9` (1.254) are on its edge. No row is ahead on C of the runtime. `csv-parse-unicode_utf8` and
`lz4-frame-decompress` stop just short, at 1.19.

The three rows of compile-scale that are ahead are the checks of the project
of 35,653 lines after an edit, 1.5 to 2.2 times. Iron's compiler is written in
C, so they are not `iron-safe` rows.

### The rows

Wall time, median in ms. The ratio is Blood / Iron: above 1, Iron is faster.
"First session" is the ratio of a whole session run half an hour before with the
same binaries, at a load of 2 to 6: the two differ by 0.6 % in the middle and
by 4.4 % at most. "Noise" is the larger median absolute deviation of the two
programs. "Ahead 20 %" needs the whole interval and both sessions at 1.20 or
more. "Level" is an interval that holds 1, or a difference under 2 %. For the
kernels Blood's time is that of the faster of its two builds.

| Row | Blood ms | Iron ms | Reference ms | Blood / Iron | 95 % interval | First session | Noise | State | Written in |
|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| `log-regex` | 11.50 | 11.08 | 27.68 | 1.04 | 1.03 to 1.05 | 1.04 | 0.7 % | ahead, thin | iron-safe |
| `log-count` | 5.19 | 4.58 | 5.71 | 1.13 | 1.13 to 1.15 | 1.15 | 1.1 % | ahead, thin | iron-safe |
| `json-filter` | 13.76 | 19.62 | 166.75 | 0.70 | 0.70 to 0.70 | 0.72 | 0.4 % | behind | runtime-c |
| `stream-gsoc-2018` | 54.76 | 71.64 | 57.99 | 0.76 | 0.76 to 0.77 | 0.77 | 0.3 % | behind | runtime-c |
| `stream-twitter` | 29.07 | 45.25 | 26.87 | 0.64 | 0.64 to 0.64 | 0.65 | 0.3 % | behind | runtime-c |
| `stream-citm_catalog` | 21.20 | 28.87 | 14.85 | 0.73 | 0.73 to 0.74 | 0.75 | 0.6 % | behind | runtime-c |
| `stream-canada` | 27.11 | 37.50 | 29.82 | 0.72 | 0.71 to 0.72 | 0.72 | 1.3 % | behind | iron-safe |
| `typed-twitter` | 19.36 | 27.83 | 14.31 | 0.70 | 0.69 to 0.70 | 0.70 | 0.6 % | behind | runtime-c |
| `typed-citm_catalog` | 14.99 | 19.68 | 12.45 | 0.76 | 0.75 to 0.76 | 0.76 | 0.7 % | behind | runtime-c |
| `typed-canada` | 17.77 | 36.93 | 23.07 | 0.48 | 0.48 to 0.48 | 0.50 | 0.5 % | behind | iron-safe |
| `floats-canada` | 18.01 | 14.45 | 23.94 | 1.25 | 1.22 to 1.29 | 1.28 | 1.9 % | ahead 20 % | iron-safe |
| `decompress` | 532.42 | 524.01 | 612.80 | 1.02 | 1.01 to 1.02 | 1.02 | 0.5 % | level | iron-safe |
| `compress-1` | 386.67 | 347.43 | 592.19 | 1.11 | 1.11 to 1.11 | 1.11 | 0.3 % | ahead, thin | iron-safe |
| `compress-6` | 829.03 | 763.80 | 1050.61 | 1.09 | 1.08 to 1.09 | 1.09 | 0.2 % | ahead, thin | iron-safe |
| `compress-9` | 1662.73 | 1326.05 | 2186.42 | 1.25 | 1.24 to 1.26 | 1.23 | 0.3 % | ahead 20 % | iron-safe |
| `lz4-block-decompress` | 616.99 | 588.28 | 554.18 | 1.05 | 1.05 to 1.05 | 1.05 | 0.3 % | ahead, thin | iron-safe |
| `lz4-block-compress` | 782.89 | 587.58 | 646.84 | 1.33 | 1.33 to 1.33 | 1.33 | 0.1 % | ahead 20 % | iron-safe |
| `lz4-frame-decompress` | 584.89 | 491.39 | 556.34 | 1.19 | 1.18 to 1.19 | 1.20 | 0.5 % | ahead, thin | iron-safe |
| `lz4-frame-compress` | 595.59 | 432.60 | 505.37 | 1.38 | 1.37 to 1.38 | 1.39 | 0.3 % | ahead 20 % | iron-safe |
| `png-photo-decode` | 128.81 | 145.22 | 460.38 | 0.89 | 0.88 to 0.89 | 0.89 | 0.8 % | behind | iron-safe |
| `png-ui-decode` | 56.92 | 57.65 | 128.09 | 0.99 | 0.98 to 1.00 | 0.98 | 0.6 % | level | iron-safe |
| `png-photo-encode` | 117.63 | 119.14 | 1169.76 | 0.99 | 0.99 to 0.99 | 0.99 | 0.4 % | level | iron-safe |
| `png-ui-encode` | 32.68 | 30.95 | 96.73 | 1.06 | 1.05 to 1.06 | 1.05 | 0.4 % | ahead, thin | iron-safe |
| `jpeg-420-decode` | 115.11 | 122.50 | 135.86 | 0.94 | 0.94 to 0.95 | 0.94 | 0.3 % | behind | iron-safe |
| `jpeg-444-decode` | 132.17 | 134.15 | 163.36 | 0.99 | 0.98 to 0.99 | 0.98 | 0.3 % | level | iron-safe |
| `jpeg-420-encode` | 140.98 | 152.45 | 126.77 | 0.92 | 0.92 to 0.93 | 0.92 | 0.2 % | behind | iron-safe |
| `jpeg-444-encode` | 202.23 | 207.13 | 188.88 | 0.98 | 0.97 to 0.98 | 0.98 | 0.2 % | behind | iron-safe |
| `webp-photo-decode` | 211.15 | 187.44 | 185.33 | 1.13 | 1.13 to 1.13 | 1.08 | 0.1 % | ahead, thin | iron-safe |
| `webp-ui-decode` | 51.79 | 52.43 | 83.58 | 0.99 | 0.98 to 1.00 | 0.99 | 0.8 % | level | iron-safe |
| `webp-ui-encode` | 25.38 | 16.71 | 361.36 | 1.52 | 1.50 to 1.52 | 1.50 | 0.7 % | ahead 20 % | iron-safe |
| `csv-parse-plain_ascii` | 253.83 | 243.87 | 488.47 | 1.04 | 1.04 to 1.05 | 1.04 | 0.3 % | ahead, thin | iron-safe |
| `csv-parse-mixed_quotes` | 188.72 | 200.41 | 446.61 | 0.94 | 0.93 to 0.94 | 0.94 | 0.9 % | behind | iron-safe |
| `csv-parse-heavy_escapes` | 215.71 | 202.47 | 468.99 | 1.07 | 1.06 to 1.07 | 1.07 | 1.4 % | ahead, thin | iron-safe |
| `csv-parse-wide_50col` | 384.87 | 384.70 | 1229.99 | 1.00 | 1.00 to 1.00 | 1.00 | 0.2 % | level | iron-safe |
| `csv-parse-unicode_utf8` | 210.61 | 176.87 | 451.98 | 1.19 | 1.19 to 1.19 | 1.20 | 0.2 % | ahead, thin | iron-safe |
| `csv-fnv-plain_ascii` | 486.96 | 476.84 | 705.63 | 1.02 | 1.02 to 1.02 | 1.02 | 0.1 % | ahead, thin | iron-safe |
| `csv-fnv-mixed_quotes` | 485.93 | 456.64 | 739.65 | 1.06 | 1.06 to 1.07 | 1.07 | 0.3 % | ahead, thin | iron-safe |
| `csv-fnv-heavy_escapes` | 431.42 | 412.56 | 756.90 | 1.05 | 1.05 to 1.05 | 1.05 | 0.3 % | ahead, thin | iron-safe |
| `csv-fnv-wide_50col` | 786.43 | 793.28 | 1557.20 | 0.99 | 0.98 to 1.00 | 0.99 | 1.2 % | level | iron-safe |
| `csv-fnv-unicode_utf8` | 487.72 | 449.70 | 709.78 | 1.08 | 1.08 to 1.09 | 1.09 | 0.2 % | ahead, thin | iron-safe |
| `csv-sum-plain_ascii` | 290.34 | 283.57 | 573.85 | 1.02 | 1.02 to 1.03 | 1.03 | 0.4 % | ahead, thin | iron-safe |
| `csv-sum-mixed_quotes` | 312.60 | 359.79 | 557.20 | 0.87 | 0.86 to 0.88 | 0.88 | 0.9 % | behind | iron-safe |
| `csv-sum-heavy_escapes` | 307.64 | 312.79 | 548.97 | 0.98 | 0.98 to 0.99 | 0.98 | 0.4 % | level | iron-safe |
| `csv-sum-wide_50col` | 802.05 | 799.66 | 1546.57 | 1.00 | 0.99 to 1.02 | 0.99 | 1.6 % | level | iron-safe |
| `csv-sum-unicode_utf8` | 339.85 | 355.77 | 594.78 | 0.96 | 0.95 to 0.96 | 0.96 | 0.7 % | behind | iron-safe |
| `csv-count-plain_ascii` | 5.00 | 4.82 | 44.18 | 1.04 | 1.05 to 1.06 | 1.07 | 3.2 % | ahead, thin | iron-safe |
| `csv-count-mixed_quotes` | 6.11 | 10.31 | 43.20 | 0.59 | 0.59 to 0.59 | 0.60 | 1.0 % | behind | iron-safe |
| `csv-count-heavy_escapes` | 7.68 | 8.13 | 48.28 | 0.94 | 0.93 to 0.95 | 0.97 | 1.0 % | behind | iron-safe |
| `csv-count-wide_50col` | 6.26 | 8.47 | 102.43 | 0.74 | 0.72 to 0.74 | 0.76 | 2.0 % | behind | iron-safe |
| `csv-count-unicode_utf8` | 6.17 | 9.84 | 44.65 | 0.63 | 0.63 to 0.64 | 0.65 | 1.3 % | behind | iron-safe |
| nbody, overflow stops | 95.17 | 98.95 | 106.74 | 0.96 | 0.96 to 0.96 | 0.97 | 0.4 % | behind | iron-safe |
| nbody, overflow wraps | 94.67 | 99.11 | 106.74 | 0.96 | 0.96 to 0.96 | 0.96 | 0.4 % | behind | iron-safe |
| spectral-norm, overflow stops | 146.92 | 147.18 | 183.78 | 1.00 | 0.99 to 1.00 | 1.00 | 0.3 % | level | iron-safe |
| spectral-norm, overflow wraps | 147.09 | 150.53 | 183.78 | 0.98 | 0.97 to 0.98 | 0.98 | 0.5 % | behind | iron-safe |
| mandelbrot, overflow stops | 432.31 | 432.44 | 432.90 | 1.00 | 1.00 to 1.00 | 1.00 | 0.4 % | level | iron-safe |
| mandelbrot, overflow wraps | 431.93 | 432.01 | 432.90 | 1.00 | 1.00 to 1.00 | 1.00 | 0.3 % | level | iron-safe |
| fannkuch-redux, overflow stops | 124.81 | 130.93 | 153.57 | 0.95 | 0.95 to 0.96 | 0.96 | 0.3 % | behind | iron-safe |
| fannkuch-redux, overflow wraps | 124.12 | 123.42 | 153.57 | 1.01 | 1.00 to 1.01 | 1.00 | 0.3 % | level | iron-safe |
| binary-trees, overflow stops | 192.76 | 170.76 | 156.68 | 1.13 | 1.11 to 1.15 | 1.14 | 1.7 % | ahead, thin | iron-safe |
| binary-trees, overflow wraps | 195.80 | 176.14 | 156.68 | 1.11 | 1.09 to 1.12 | 1.11 | 1.6 % | ahead, thin | iron-safe |

| Row | Load before | Blood M instr | Iron M instr | Blood M cycles | Iron M cycles | Blood peak MB | Iron peak MB | Iron against the reference |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `log-regex` | 1.31 | 185.6 | 174.3 | 48.4 | 46.2 | 5.6 | 52.7 | 2.50 times ripgrep |
| `log-count` | 1.45 | 64.9 | 63.1 | 22.2 | 19.4 | 3.9 | 52.3 | 1.25 times ripgrep |
| `json-filter` | 1.45 | 224.4 | 508.9 | 60.1 | 84.1 | 18.3 | 17.3 | 8.50 times jq |
| `stream-gsoc-2018` | 1.38 | 492.3 | 852.0 | 249.4 | 324.9 | 5.2 | 5.8 | 0.81 times simdjson On-Demand |
| `stream-twitter` | 1.41 | 486.5 | 966.6 | 128.9 | 197.6 | 2.5 | 3.0 | 0.59 times simdjson On-Demand |
| `stream-citm_catalog` | 1.41 | 351.9 | 670.4 | 93.4 | 125.2 | 3.6 | 3.9 | 0.51 times simdjson On-Demand |
| `stream-canada` | 1.38 | 658.6 | 1,164.0 | 116.7 | 161.3 | 4.1 | 4.2 | 0.80 times simdjson On-Demand |
| `typed-twitter` | 1.98 | 360.8 | 702.1 | 82.0 | 118.6 | 3.6 | 4.8 | 0.51 times yyjson |
| `typed-citm_catalog` | 2.06 | 241.0 | 524.1 | 63.6 | 83.6 | 4.3 | 5.5 | 0.63 times yyjson |
| `typed-canada` | 2.06 | 518.4 | 1,005.6 | 75.2 | 157.9 | 5.2 | 5.3 | 0.62 times yyjson |
| `floats-canada` | 1.41 | 402.7 | 361.3 | 78.5 | 61.4 | 3.8 | 9.8 | 1.66 times fast_float |
| `decompress` | 2.06 | 6,330.8 | 6,856.0 | 2,318.2 | 2,283.3 | 349.1 | 349.3 | 1.17 times libdeflate |
| `compress-1` | 2.25 | 4,577.9 | 5,492.4 | 1,656.9 | 1,487.0 | 281.8 | 282.8 | 1.70 times libdeflate |
| `compress-6` | 1.94 | 16,429.1 | 18,769.5 | 3,567.7 | 3,286.3 | 282.2 | 282.8 | 1.38 times libdeflate |
| `compress-9` | 1.8 | 31,609.9 | 27,806.7 | 7,166.0 | 5,709.2 | 282.7 | 282.8 | 1.65 times libdeflate |
| `lz4-block-decompress` | 1.52 | 6,478.4 | 6,702.8 | 2,681.5 | 2,558.8 | 366.3 | 366.6 | 0.94 times liblz4 |
| `lz4-block-compress` | 1.57 | 7,811.8 | 7,167.4 | 3,375.1 | 2,530.0 | 265.5 | 265.7 | 1.10 times liblz4 |
| `lz4-frame-decompress` | 1.42 | 4,278.7 | 5,232.1 | 2,576.9 | 2,145.5 | 366.4 | 366.7 | 1.13 times liblz4 |
| `lz4-frame-compress` | 1.51 | 5,449.8 | 5,323.2 | 2,572.2 | 1,861.3 | 269.7 | 265.5 | 1.17 times liblz4 |
| `png-photo-decode` | 1.46 | 1,767.3 | 1,973.8 | 556.4 | 628.4 | 91.7 | 92.8 | 3.17 times libpng |
| `png-ui-decode` | 1.58 | 507.9 | 500.7 | 248.8 | 252.1 | 69.4 | 70.4 | 2.22 times libpng |
| `png-photo-encode` | 1.54 | 2,450.9 | 3,452.9 | 504.0 | 508.7 | 89.6 | 119.8 | 9.82 times libpng |
| `png-ui-encode` | 1.67 | 661.2 | 761.8 | 137.4 | 129.1 | 69.5 | 119.8 | 3.13 times libpng |
| `jpeg-420-decode` | 1.67 | 2,089.7 | 2,505.2 | 492.9 | 524.3 | 71.0 | 72.3 | 1.11 times libjpeg-turbo |
| `jpeg-444-decode` | 1.72 | 2,485.5 | 2,961.2 | 567.0 | 575.1 | 71.0 | 72.6 | 1.22 times libjpeg-turbo |
| `jpeg-420-encode` | 1.66 | 2,437.6 | 3,129.4 | 605.2 | 654.3 | 69.7 | 77.1 | 0.83 times libjpeg-turbo |
| `jpeg-444-encode` | 1.96 | 3,890.7 | 4,335.6 | 868.0 | 889.1 | 69.7 | 77.2 | 0.91 times libjpeg-turbo |
| `webp-photo-decode` | 2.29 | 2,550.2 | 2,433.9 | 908.9 | 809.0 | 70.2 | 70.1 | 0.99 times libwebp |
| `webp-ui-decode` | 2.08 | 651.7 | 875.5 | 223.9 | 227.4 | 85.9 | 69.4 | 1.59 times libwebp |
| `webp-ui-encode` | 2.08 | 510.1 | 217.0 | 104.9 | 68.7 | 101.8 | 75.0 | 21.62 times libwebp |
| `csv-parse-plain_ascii` | 1.43 | 2,799.8 | 2,945.1 | 1,151.0 | 1,106.5 | 52.1 | 52.7 | 2.00 times csv-core |
| `csv-parse-mixed_quotes` | 1.37 | 3,922.1 | 3,589.7 | 806.0 | 864.1 | 52.2 | 52.7 | 2.23 times csv-core |
| `csv-parse-heavy_escapes` | 1.44 | 4,666.5 | 4,260.0 | 923.6 | 862.1 | 52.2 | 52.7 | 2.32 times csv-core |
| `csv-parse-wide_50col` | 1.62 | 5,526.6 | 4,720.1 | 1,654.2 | 1,661.3 | 52.1 | 52.7 | 3.20 times csv-core |
| `csv-parse-unicode_utf8` | 1.71 | 3,879.8 | 3,050.0 | 906.3 | 762.0 | 52.1 | 52.7 | 2.56 times csv-core |
| `csv-fnv-plain_ascii` | 1.62 | 4,782.6 | 4,615.3 | 2,114.8 | 2,072.6 | 52.1 | 52.7 | 1.48 times csv-core |
| `csv-fnv-mixed_quotes` | 1.81 | 5,728.8 | 5,567.1 | 2,096.3 | 1,971.1 | 52.2 | 52.7 | 1.62 times csv-core |
| `csv-fnv-heavy_escapes` | 2.81 | 6,464.0 | 6,197.8 | 1,857.1 | 1,777.1 | 52.2 | 52.7 | 1.83 times csv-core |
| `csv-fnv-wide_50col` | 2.5 | 6,743.9 | 6,130.9 | 3,358.7 | 3,423.7 | 52.1 | 52.7 | 1.96 times csv-core |
| `csv-fnv-unicode_utf8` | 2.44 | 5,603.8 | 4,948.0 | 2,112.0 | 1,948.8 | 52.1 | 52.7 | 1.58 times csv-core |
| `csv-sum-plain_ascii` | 2.77 | 4,915.6 | 4,789.5 | 1,252.7 | 1,225.9 | 52.1 | 52.7 | 2.02 times csv-core |
| `csv-sum-mixed_quotes` | 2.43 | 5,447.5 | 5,590.1 | 1,349.4 | 1,552.3 | 52.2 | 52.7 | 1.55 times csv-core |
| `csv-sum-heavy_escapes` | 2.09 | 5,916.7 | 5,889.4 | 1,323.8 | 1,348.0 | 52.2 | 52.7 | 1.76 times csv-core |
| `csv-sum-wide_50col` | 1.97 | 7,268.1 | 6,758.1 | 3,448.9 | 3,492.9 | 52.1 | 52.7 | 1.93 times csv-core |
| `csv-sum-unicode_utf8` | 2.29 | 5,509.0 | 4,885.7 | 1,469.9 | 1,543.2 | 52.1 | 52.7 | 1.67 times csv-core |
| `csv-count-plain_ascii` | 2.07 | 58.4 | 82.3 | 20.6 | 19.5 | 2.4 | 52.7 | 9.16 times csv crate |
| `csv-count-mixed_quotes` | 2.07 | 105.5 | 168.9 | 25.0 | 43.2 | 2.5 | 52.7 | 4.19 times csv crate |
| `csv-count-heavy_escapes` | 2.07 | 136.2 | 159.6 | 31.8 | 33.8 | 2.6 | 52.7 | 5.94 times csv crate |
| `csv-count-wide_50col` | 1.98 | 106.0 | 182.6 | 25.2 | 35.5 | 2.5 | 52.7 | 12.09 times csv crate |
| `csv-count-unicode_utf8` | 1.98 | 117.0 | 171.3 | 25.1 | 41.1 | 2.5 | 52.7 | 4.54 times csv crate |

Sizes in bytes of the twelve Silesia files, compressed:

| Level | Iron | Blood | libdeflate |
|---|---:|---:|---:|
| 1 | 73,956,017 | 73,420,052 | 73,503,064 |
| 6 | 66,779,716 | 66,789,619 | 67,510,056 |
| 9 | 66,098,358 | 65,153,365 | 66,715,157 |

### What the labels rest on

Every Iron program of the suites with receipts was sampled on this commit, and
the function on top of the stack looked up in the sources.

- The regex engine, `to_float`, lz4, deflate and inflate, the picture codecs,
  the csv reader and the kernels show Iron only, beside the system's memory
  functions: `iron-safe`.
- The steps of the JSON readers are Iron since #3588. What is left in C is the
  call that makes a String of a key or a string (`iron_json.c`) and the pages
  it comes from: 11 % of the samples of `stream-twitter`, 7 % of
  `stream-citm_catalog`, 4 % of `stream-gsoc-2018`, 6 % of `json-filter`, 8 %
  of `typed-twitter` and 2 % of `typed-citm_catalog`. These stay `runtime-c`.
- `stream-canada` and `typed-canada` show no C: canada has next to no strings.
  They are `iron-safe` now and were `runtime-c`.

### The kernels

| Kernel | Program | ms | M instr |
|---|---|---:|---:|
| nbody | Iron, wraps | 99.1 | 1,399 |
| nbody | Iron `--check-overflow`, stops | 98.9 | 1,399 |
| nbody | Blood, stops | 111.4 | 1,459 |
| nbody | Blood thin LTO, stops | 95.2 | 1,214 |
| nbody | Blood, changed source, wraps | 111.1 | 1,459 |
| nbody | Blood thin LTO, changed source, wraps | 94.7 | 1,214 |
| nbody | C, no checks | 106.7 | 1,231 |
| spectral-norm | Iron, wraps | 150.5 | 2,896 |
| spectral-norm | Iron `--check-overflow`, stops | 147.2 | 2,771 |
| spectral-norm | Blood, stops | 147.1 | 2,765 |
| spectral-norm | Blood thin LTO, stops | 146.9 | 2,765 |
| spectral-norm | Blood, changed source, wraps | 147.1 | 2,765 |
| spectral-norm | Blood thin LTO, changed source, wraps | 147.1 | 2,765 |
| spectral-norm | C, no checks | 183.8 | 2,512 |
| mandelbrot | Iron, wraps | 432.0 | 5,400 |
| mandelbrot | Iron `--check-overflow`, stops | 432.4 | 5,416 |
| mandelbrot | Blood, stops | 432.3 | 5,405 |
| mandelbrot | Blood thin LTO, stops | 432.5 | 5,405 |
| mandelbrot | Blood, changed source, wraps | 431.9 | 5,389 |
| mandelbrot | Blood thin LTO, changed source, wraps | 432.5 | 5,389 |
| mandelbrot | C, no checks | 432.9 | 5,379 |
| fannkuch-redux | Iron, wraps | 123.4 | 1,316 |
| fannkuch-redux | Iron `--check-overflow`, stops | 130.9 | 1,376 |
| fannkuch-redux | Blood, stops | 124.8 | 1,333 |
| fannkuch-redux | Blood thin LTO, stops | 126.0 | 1,330 |
| fannkuch-redux | Blood, changed source, wraps | 126.3 | 1,321 |
| fannkuch-redux | Blood thin LTO, changed source, wraps | 124.1 | 1,325 |
| fannkuch-redux | C, no checks | 153.6 | 1,268 |
| binary-trees | Iron, wraps | 176.1 | 5,393 |
| binary-trees | Iron `--check-overflow`, stops | 170.8 | 5,425 |
| binary-trees | Blood, stops | 209.6 | 6,139 |
| binary-trees | Blood thin LTO, stops | 192.8 | 5,737 |
| binary-trees | Blood, changed source, wraps | 209.0 | 6,094 |
| binary-trees | Blood thin LTO, changed source, wraps | 195.8 | 5,684 |
| binary-trees | C, no checks | 156.7 | 5,029 |

A first run of the 24 rounds overlapped with a script of ours and was thrown
away; this is the second. The ratios of the two agree but for binary-trees,
1.09 and 1.06 there.

### compile-scale

Median wall time in seconds: two runs of a cold row, three of the others after
one of warm-up. The languages are measured one after the other, not in turn,
which is how `measure.py` does it. Load 1.4 to 7.2, most of it the builds
themselves. Cargo 1.99.0, Go 1.27.3. Builds and tests of Iron are made with
`--dev`. The state leaves out the slowest of three runs on both sides.

| Lines | Row | Blood s | Iron s | Cargo s | Go s | Blood / Iron | State |
|---|---|---:|---:|---:|---:|---:|---|
| 35,653 | `cold_build_dev` | 1.161 | 1.271 | 1.150 | 1.625 | 0.91 | level |
| 35,653 | `cold_build_release` | 1.053 | 2.588 | 1.029 | - | 0.41 | behind |
| 35,653 | `body_leaf_check` | 0.030 | 0.014 | 0.075 | - | 2.17 | ahead 20 % |
| 35,653 | `body_mid_check` | 0.031 | 0.014 | 0.215 | - | 2.20 | ahead 20 % |
| 35,653 | `sig_mid_break_check` | 0.032 | 0.021 | 0.087 | - | 1.50 | ahead 20 % |
| 35,653 | `body_leaf_build` | 0.237 | 0.589 | 0.130 | 0.136 | 0.40 | behind |
| 35,653 | `body_mid_build` | 0.236 | 0.594 | 0.269 | 0.162 | 0.40 | behind |
| 35,653 | `body_leaf_test_one` | 0.108 | 0.873 | 0.397 | 0.186 | 0.12 | behind |
| 35,653 | `test_unchanged` | 0.005 | 0.799 | 0.311 | 0.083 | 0.00688 | behind |
| 1,044,873 | `cold_build_dev` | 11.005 | 27.788 | 17.307 | 9.652 | 0.40 | behind |
| 1,044,873 | `cold_build_release` | 14.115 | 68.335 | 18.771 | - | 0.21 | behind |
| 1,044,873 | `body_leaf_check` | 0.048 | 0.145 | 0.220 | - | 0.33 | behind |
| 1,044,873 | `body_mid_check` | 0.049 | 0.130 | 2.426 | - | 0.38 | behind |
| 1,044,873 | `sig_mid_break_check` | 0.176 | 0.198 | 0.203 | - | 0.89 | behind |
| 1,044,873 | `body_leaf_build` | 1.977 | 21.599 | 0.323 | 0.605 | 0.0915 | behind |
| 1,044,873 | `body_mid_build` | 1.927 | 21.574 | 3.323 | 0.773 | 0.0893 | behind |
| 1,044,873 | `body_leaf_test_one` | 0.208 | 22.286 | 0.575 | 0.455 | 0.00932 | behind |
| 1,044,873 | `test_unchanged` | 0.010 | 22.472 | 4.206 | 0.372 | 0.000463 | behind |

### The other ways to read JSON

Not rows of a suite: median ms, 15 rounds, as in the section of 2026-12-28
below.

| Row | Blood ms | parse | parse, lent | stream | stream, lent | Blood / stream, lent |
|---|---:|---:|---:|---:|---:|---:|
| `json-filter` | 13.67 | 19.59 | 17.95 | 19.12 | 15.72 | 0.87 |
| `stream-twitter` | 29.24 | 45.48 | 37.55 | 51.24 | 37.67 | 0.78 |
| `stream-citm_catalog` | 21.44 | 29.15 | 27.17 | 30.05 | 24.04 | 0.89 |
| `stream-canada` | 27.00 | 37.71 | 37.30 | 38.57 | 38.46 | 0.70 |
| `stream-gsoc-2018` | 54.90 | 72.34 | 68.57 | 68.69 | 61.00 | 0.90 |

`JsonReader.stream` is slower than it was on 2026-12-29, when it was level with
Blood on the four documents: it needs 33 to 46 % more instructions since two
later changes (#4286).

### SQLite, the reading cells

Against SQLite 3.45.1 only: Blood's engine is not public, and its published
figures are instructions on x86-64, which cannot be laid beside these. Median
ms of 24 rounds, above 1 Iron is faster:

| Cell | SQLite ms | Iron ms | SQLite / Iron | 95 % interval |
|---|---:|---:|---:|---:|
| `img_pk_scatter_1` | 37.2 | 60.9 | 0.61 | 0.61 to 0.61 |
| `del_ro_count` | 57.7 | 31.0 | 1.86 | 1.84 to 1.88 |
| `del_ro_sum` | 56.1 | 28.6 | 1.96 | 1.96 to 1.98 |
| `del_ro_filt_agg` | 44.8 | 46.5 | 0.96 | 0.96 to 0.97 |
| `del_ro_group_by` | 74.0 | 20.8 | 3.55 | 3.51 to 3.61 |
| `top10` | 35.1 | 39.8 | 0.88 | 0.88 to 0.89 |
| `order_by_10k` | 26.4 | 52.8 | 0.50 | 0.50 to 0.50 |
| `in_subq_100k` | 49.3 | 25.8 | 1.91 | 1.89 to 1.98 |
| `join_10k_1k` | 13.5 | 91.3 | 0.15 | 0.15 to 0.15 |
| `indexed_eq_100` | 42.5 | 90.6 | 0.47 | 0.47 to 0.47 |

The engine is Iron. In `img_pk_scatter_1`, `del_ro_group_by`,
`order_by_10k`, `join_10k_1k` and `indexed_eq_100` 25 to 39 % of the samples are
C of the runtime, in calls that the compiler adds: pins, counted references and
lent ranges (#3756).

### Where the rest is lost

| Rows behind | Largest known cause | Issue |
|---|---|---|
| `json-filter`, `stream-*` | the document is checked before the first read (6 to 29 % of the samples), and every key and string is copied into a String of its own | #4287; the other reader, #4286 |
| `typed-*` | objects, `Result` values and optionals are built in a temporary and copied | #3666 |
| `csv-count-*` | the loop over 64 bytes takes 1.2 to 1.7 times the instructions of Blood's | #3377 |
| `csv-parse-mixed_quotes`, `csv-sum-mixed_quotes`, `csv-sum-unicode_utf8` | the branches at the ends of quoted fields; for the sums the loop of the program over short fields as well | #3377 |
| `png-photo-decode` | not looked for on arm64. Half of the samples are in inflate, 37 % in undoing the average filter | #3374 |
| `jpeg-420-decode`, `jpeg-420-encode`, `jpeg-444-encode` | not looked for on arm64. Iron needs 20, 28 and 11 % more instructions than Blood; writing 4:2:0, 46 % of the samples are in the conversion of the colours | #3374 |
| nbody | which pairs of coordinates clang's vectorizer groups | #3375 |
| spectral-norm, overflow wraps | not known: with the check on, the same program needs 4 % fewer instructions | #3375 |
| fannkuch-redux, overflow stops | the overflow checks of the inner loops, 5 % more instructions than without them | #3640, #3375 |
| compile-scale, builds and one test after an edit | the whole program is lowered and written as C again after each edit | #3376, #3515 |
| compile-scale, `test_unchanged` and the large builds on macOS | no result of a build or a test is kept on macOS | #3568 |
| compile-scale, checks of the large project | not split up on macOS; on Linux half of it is system time, for reading and packing 4,501 files | #3376 |
| compile-scale, cold builds | the time of the C compiler, and `ironc` on one thread: an edit build of the large project, where the C compiler has little to do, takes 22 s on one processor | #3376 |

### Not measured here

| Suite | Why |
|---|---|
| scheduler, 11 rows (#3380) | Linux only: `threads.py` counts with `perf_event_open` and chooses the processors, and macOS has neither |
| one billion rows, 3 rows (#3615) | Linux only for the same reason, and the fastest C program beside it is written for x86-64 |
| connections, 8 rows (#3379) | Linux only: every measurement has the C program with epoll at the other end |

`build.sh` did not get through on a Mac with the current clang: zlib 1.3, which
libpng needs, takes macOS for the system before it. It has a flag for that now.

## The first measurement, 2026-12-27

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
