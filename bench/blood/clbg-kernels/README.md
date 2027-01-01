# Five kernels against Blood and C

nbody, spectral-norm, mandelbrot, fannkuch-redux and binary-trees of the
Computer Language Benchmarks Game, as [Blood](https://blood-lang.org)
publishes them in `benches/clbg-kernels` ("strict 1:1", one thread, no
unsafe code): the same algorithm and the same layout of the data in every
language. The Iron programs follow Blood's line by line. Every program must
print the same bytes as the C program before anything is timed.

```sh
IRONC=build/ironc BLOOD=/path/to/blood bench/blood/clbg-kernels/run.sh
IRONC=build/ironc bench/blood/clbg-kernels/run.sh --only nbody --rounds 40
```

`build.sh` fetches Blood's sources (commit `0e90979c`) into
`~/.cache/iron-clbg` (`CLBG_DIR`) and builds; `measure.py` runs the sides of
a kernel one after the other, in an order that changes from round to round,
and prints the medians of the wall time and of the processor time. `--count`
adds instructions counted by callgrind on Linux; on macOS the system counts
them. The Blood compiler is not downloaded; version 0.0.25 was used. It is run
by hand and is not a test.

| kernel | size |
|---|---:|
| nbody | 5,000,000 steps |
| spectral-norm | 2,500 |
| mandelbrot | 4,000 |
| fannkuch-redux | 10 |
| binary-trees | 16 |

## Flags

| side | flags |
|---|---|
| Iron | `ironc build --release --target-cpu=x86-64-v3` ("iron"), and with `--check-overflow` ("iron-checked") |
| C | the clang of Iron's toolchain, `-O3 -march=x86-64-v3`; mandelbrot also `-ffp-contract=off`, as Blood builds it |
| Blood | `--release` ("blood") and `--release --lto=thin` ("blood-thin"), `BLOOD_CPU=x86-64-v3` |
| Blood, changed source | the same two builds of a copy with `@overflow(wrap)` on every function ("blood-wrap", "blood-thin-wrap") |

On arm64 every side is built for the machine itself (`native`).

Iron is not built with anything a program would not have by default except
the processor. What `ironc` gives its C compiler is `-O3 -march=x86-64-v3
-fwrapv -fno-strict-aliasing -ffp-contract=off`, among others.

## What is not the same

- **Checks.** Iron programs run with the checks of every program: bounds of
  each index, null, shifts, and the borrow checker when they are built. They
  use no unchecked construct. C has none of these checks.
- **Integer overflow.** It wraps in an Iron release build unless
  `--check-overflow` is given, and stops the program in Blood, in release
  builds too. So there are two pairs to compare: "iron --check-overflow"
  with Blood's programs as Blood publishes them, where an overflow stops
  both, and "iron" with "changed source", where it wraps in both. Blood has
  no flag that turns its check off, but an attribute of a function does, and
  those rows are its programs with it on every function. **Iron has to be
  ahead in both pairs.** `spectral_norm.iron` returns from a loop's function
  when `n` is over 1,000,000,000, as Blood's program does: that bound is what
  shows that `(i + j) * (i + j + 1)` fits, and no check is left in the loop.
- **Multiply and add.** clang fuses the two in the C program of nbody, which
  rounds once instead of twice. Neither Iron nor Blood does that.
- **Memory.** All sides allocate one cell for each node of binary-trees. The
  root is a value in Iron, not a cell. C uses the `malloc` of the system; Iron
  and Blood have an allocator of their own for small cells. A cell is 16
  bytes in Iron and in C, and 24 in Blood.

## Figures

**Exploratory**, of 1 January 2027: x86-64, a machine that was busy with
other work all the time, 15 rounds. That is why the table has the processor
time and not the wall time. It gives the median and, in brackets, the range
of the middle half of the rounds. Where that range is wide (nbody,
spectral-norm) the median says little; the instructions, one run of each
under callgrind, do not depend on the load. Blood 0.0.25; Iron is commit
6643a624 with the allocator for the cells of recursive enums (#4278).

Overflow stops the program:

| kernel | Iron | Blood | Blood, thin LTO | C (no checks) |
|---|---:|---:|---:|---:|
| nbody | 136 ms (135 to 223) | 256 ms (190 to 390) | 184 ms (163 to 393) | 193 ms (159 to 252) |
| spectral-norm | 363 ms (273 to 485) | 286 ms (254 to 437) | 323 ms (299 to 412) | 274 ms (267 to 448) |
| mandelbrot | 765 ms (748 to 880) | 813 ms (755 to 851) | 802 ms (759 to 888) | 817 ms (757 to 858) |
| fannkuch-redux | 195 ms (191 to 197) | 213 ms (210 to 215) | 215 ms (210 to 223) | 185 ms (182 to 189) |
| binary-trees | 132 ms (130 to 139) | 281 ms (275 to 295) | 289 ms (285 to 294) | 279 ms (255 to 306) |

Overflow wraps:

| kernel | Iron | Blood, changed source | the same, thin LTO |
|---|---:|---:|---:|
| nbody | 150 ms (135 to 332) | 246 ms (186 to 391) | 182 ms (163 to 376) |
| spectral-norm | 286 ms (250 to 487) | 272 ms (253 to 369) | 310 ms (283 to 500) |
| mandelbrot | 836 ms (764 to 869) | 797 ms (749 to 863) | 805 ms (782 to 866) |
| fannkuch-redux | 202 ms (198 to 203) | 199 ms (194 to 201) | 194 ms (192 to 195) |
| binary-trees | 131 ms (121 to 138) | 279 ms (268 to 285) | 283 ms (275 to 301) |

Instructions, in millions (the C program has no checks):

| kernel | Iron, stops | Blood | Blood, thin LTO | Iron, wraps | Blood, changed source | the same, thin LTO | C |
|---|---:|---:|---:|---:|---:|---:|---:|
| nbody | 1,305 | 1,615 | 1,390 | 1,305 | 1,615 | 1,390 | 1,130 |
| spectral-norm | 2,598 | 2,660 | 3,629 | 2,658 | 2,660 | 3,629 | 3,316 |
| mandelbrot | 5,462 | 5,504 | 5,504 | 5,430 | 5,472 | 5,472 | 5,462 |
| fannkuch-redux | 1,612 | 1,417 | 1,414 | 1,398 | 1,429 | 1,431 | 1,244 |
| binary-trees | 1,586 | 4,062 | 4,248 | 1,503 | 3,995 | 4,180 | 3,374 |

The mark is 20% ahead of the faster Blood build in both pairs:

- **binary-trees** is past it, at about 2.1 times. Before the allocator it
  was level with Blood and C, with 3,766 million instructions: most of the
  time was `malloc` and `free`.
- **nbody** is past it by a little: 1.21 times where overflow wraps and 1.35
  where it stops, by the medians. By the faster quarter of the rounds, which
  varies less, it is 1.21 in both.
- **spectral-norm** is not past it. Iron runs fewer instructions than either
  Blood build, but in these rounds its median is behind Blood's: by 27% where
  overflow stops and by 5% where it wraps, with ranges that overlap almost
  whole. An earlier session had the fastest runs within 1% of each other. The
  time is one chain of additions of floating-point numbers, the same on every
  side.
- **mandelbrot** is level with Blood and C: one chain of floating-point
  operations for each pixel, the same on every side.
- **fannkuch-redux** is 1.09 times ahead where overflow stops and 4% behind
  where it wraps. Most of its time goes to branches the processor cannot
  predict; C without any check is 1.05 to 1.15 times ahead of Blood.
