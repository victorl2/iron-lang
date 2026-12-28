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
and prints the medians. `--count` adds instructions counted by callgrind on
Linux; on macOS the system counts them. The Blood compiler is not
downloaded; version 0.0.25 was used. It is run by hand and is not a test.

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
| Iron | `ironc build --release --target-cpu=x86-64-v3` |
| C | the clang of Iron's toolchain, `-O3 -march=x86-64-v3`; mandelbrot also `-ffp-contract=off`, as Blood builds it |
| Blood | `--release` ("blood") and `--release --lto=thin` ("blood-thin"), `BLOOD_CPU=x86-64-v3` |

On arm64 every side is built for the machine itself (`native`).

Iron is not built with anything a program would not have by default except
the processor. What `ironc` gives its C compiler is `-O3 -march=x86-64-v3
-fwrapv -fno-strict-aliasing -ffp-contract=off`, among others.

## What is not the same

- **Checks.** Iron programs run with the checks of every program: bounds of
  each index, null, shifts, and the borrow checker when they are built. They
  use no unchecked construct. **Integer overflow wraps in Iron and stops the
  program in Blood**; C has none of these checks. Where the numbers are
  integers this favours Iron.
- **Multiply and add.** clang fuses the two in the C program of nbody, which
  rounds once instead of twice. Neither Iron nor Blood does that.
- **Memory.** All sides allocate one cell for each node of binary-trees. The
  root is a value in Iron, not a cell. C and Iron use the `malloc` of the
  system; Blood has an allocator of its own for small cells. A cell is 24
  bytes in Iron and in Blood, and 16 in C.
