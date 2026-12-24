# The GPU run of the ml library

No CI runner has a GPU: the GitHub-hosted runners have none, and the `ml`
workflow installs the CPU package only. Everything the ml library does on a
CUDA device is therefore tested by one command, run by hand on a machine
with an NVIDIA GPU:

```
scripts/ml/gpu_run.sh BUILD_DIR [OUT_DIR]
```

It needs `BUILD_DIR/iron`, the CUDA package and the CPU package of the
tree's bridge ABI in `~/.iron/ml` (`iron ml install cu132`, `iron ml
install cpu`), and a visible device. It took 28 minutes on an RTX 4080 with
the native side of the parity test already built (20 to 40 minutes more
per package the first time).

## When

- **Every release**, before Full CI is started
  ([release-runbook.md](release-runbook.md), step 1). A failed step stops
  the release.
- **Every pull request that changes** `src/ml/bridge`, `iron_ml_abi.h`,
  device handling, pinned memory, autocast, cuDNN or CUDA determinism in
  `src/stdlib/ml_*.iron`, the package (`src/ml/libtorch.pin`,
  `build_backend.sh`, `src/cli/ml_backend.c`) or the GPU tests. Its
  description quotes the record.

The run of a release goes into the table at the end of this file.

## The steps

| step | what | ctest name |
|---|---|---|
| `gpu` | the programs of `tests/integration/ml/gpu`, `repro.iron`, `checkpoint_errors.iron`, `param_groups.iron` and `hook_panic.iron` on `cuda:0` | `test_ml_gpu` |
| `gpu-asan` | the same under AddressSanitizer with leak checking | `test_ml_gpu_asan` |
| `gpu-tsan` | the same under ThreadSanitizer | `test_ml_gpu_tsan` |
| `backend-asan` | the CPU programs under AddressSanitizer against the CUDA package | `test_ml_backend_asan` with `IRON_ML_BACKEND` naming the package |
| `backend-tsan` | `data_workers.iron` and `hook_threads.iron` under ThreadSanitizer against the CUDA package | `test_ml_backend_tsan`, the same way |
| `frontend-gpu` | every program of `tests/integration/ml/frontend` against its native C++ twin on `cuda:0`, bit for bit (#2812) | `test_ml_frontend_gpu` |
| `frontend-gpu-asan` | the same with the Iron side under AddressSanitizer with leak checking | `test_ml_frontend_gpu_asan` |
| `frontend-gpu-tsan` | the same with the Iron side under ThreadSanitizer | `test_ml_frontend_gpu_tsan` |
| `parity-cpu` | the parity cases on the CPU, kept for `cuda-gaps` | `test_ml_parity` |
| `parity-gpu` | the parity cases against native C++ on `cuda:0` | `test_ml_parity_gpu` |
| `parity-gpu-asan` | the same with the Iron side under AddressSanitizer | `test_ml_parity_gpu_asan` |
| `parity-gpu-tsan` | the same with the Iron side under ThreadSanitizer | `test_ml_parity_gpu_tsan` |
| `cuda-gaps` | `tests/integration/ml/gpu/cuda_gaps.py`: no case gives a value on the CPU and an error on `cuda:0` but those `cuda_gaps.txt` names | none: it needs the outputs of both parity runs |
| `cuda-cases` | `tests/integration/ml/gpu/cuda_cases.py`: what each parity case did on `cuda:0` (a result on the device, a host value, an error path, a listed gap) is what `cuda_cases.tsv` records | none: it needs the outputs of both parity runs |

The ctest tests exit 77 (skipped, which ctest counts as passed) without a
CUDA package or a device, so they are harmless in the suite and say nothing
there. `gpu_run.sh` counts a skipped step as failed.

## The CUDA columns of the inventories

`src/ml/gen/inventory.tsv` has a `cuda` column that `ml_ops.py generate`
derives from `tests/integration/ml/gpu/cuda_cases.tsv`, the record of what
each parity case did on `cuda:0`. Only a GPU run can write that record:

```
scripts/ml/gpu_run.sh build-bc out
python3 tests/integration/ml/gpu/cuda_cases.py out/parity.cpu.iron.out out/parity.cuda.iron.out \
    out/parity.cuda.txt tests/integration/ml/gpu/cuda_gaps.txt tests/integration/ml/gpu/cuda_cases.tsv --write
python3 src/ml/gen/ml_ops.py generate
```

A parity case added where there is no GPU has no line in the record, and
its overload's `cuda` cell says `unrun` until the next GPU run; the
`cuda-cases` step fails until the record is rewritten. The `cuda` column of
`src/ml/frontend_inventory.tsv` is written by hand and checked by
`test_ml_frontend_inventory`: `test_ml_frontend_gpu` needs an evidence
program under `frontend/` that takes a device, `test_ml_gpu` a program of
the GPU pass that uses the row's names.

A frontend program that prints `LABEL: error` for a step an element type
does not have is also run on the CPU by its Iron side, and a step that is
a value there and an error on `cuda:0` must be a line of
`frontend/cuda_errors.txt`; a line that would be compared within a bound
instead of as bits must be a line of `frontend/cuda_bounds.txt` with its
bound and the reason (none today).

## What the sanitizer steps need

- **`protect_shadow_gap=0`** in `ASAN_OPTIONS`: the CUDA driver maps memory
  where AddressSanitizer reserves its shadow gap, and CUDA does not start
  without it ("out of memory" from `cudaGetDeviceCount`). The scripts set
  it; a user who builds a CUDA program with AddressSanitizer must too.
- **LibTorch's directory on `LD_LIBRARY_PATH`** for the parity program
  under AddressSanitizer and under ThreadSanitizer: `libtorch_cuda.so` loads `libtorch_cuda_linalg.so`
  by name at the first linalg call and finds it through its own run path;
  AddressSanitizer's `dlopen` searches from the program instead. Without it
  76 linalg cases fail with "Error in dlopen".
- **`gpu/tsan_libtorch.supp`**: LibTorch is not instrumented, so
  ThreadSanitizer does not see the reference counts that order the use of
  a `GraphTask`, its ready queue and its `Future` on the autograd device
  thread and their destruction on the calling thread. Three suppressions
  name those objects. Without them every program that calls `backward` on
  `cuda:0` reports a race inside `libtorch_cpu.so` (13 reports in the run of
  2026-12-23).
- **`gpu/lsan_libtorch.supp`**: thread-local blocks of LibTorch's OpenMP and
  MKL worker threads, reported about once in 35 runs of `determinism.iron`.

## The kernel cache

LibTorch compiles some CUDA kernels on the device at first use and keeps
them in `~/.cache/torch/kernels`; it does not compile one it finds there.
The ml test scripts set `PYTORCH_KERNEL_CACHE_PATH` to an empty directory
of their own, so a test fails on a machine that cannot compile a kernel
even when an earlier program on that machine could (#2835 was hidden this
way for the kernels a probe had compiled).

## Records

### 2026-12-24, the front end programs and the CUDA columns of #2812 (bridge ABI 19)

- compiler: ironc 9.0.0-alpha.dev.74+gf096f7d7 (f096f7d7 2026-12-24)
- package: libtorch-2.15.0-cu132-abi19 (bridge ABI 19, LibTorch 2.15.0+cu132 CUDA 13.2 toolkit none)
- device: NVIDIA GeForce RTX 4080, 580.105.08

| step | result | seconds | |
|---|---|---|---|
| gpu | pass | 338 | ml OK (--gpu) |
| gpu-asan | pass | 523 | ml OK (--gpu --asan) |
| gpu-tsan | pass | 311 | ml OK (--gpu --tsan) |
| backend-asan | pass | 98 | ml OK (--asan) |
| backend-tsan | pass | 6 | ml OK (--tsan) |
| frontend-gpu | pass | 213 | frontend OK (--gpu): 19 programs |
| frontend-gpu-asan | pass | 367 | frontend OK (--gpu --asan): 19 programs |
| frontend-gpu-tsan | pass | 476 | frontend OK (--gpu --tsan): 19 programs |
| parity-cpu | pass | 131 | parity OK: 2291 cases on cpu agree (2354 tensors compared, 738 expected errors) |
| parity-gpu | pass | 114 | parity OK: 2291 cases on cuda agree (2082 tensors compared, 919 expected errors) |
| parity-gpu-asan | pass | 308 | parity OK: 2291 cases on cuda agree (2082 tensors compared, 919 expected errors) |
| cuda-gaps | pass | 2 | cuda_gaps OK: 193 of 2291 cases give a value on the CPU and an error on cuda:0, all listed (3 cpu-generator, 9 no-cuda-kernel, 181 nvrtc-builtins) |
| cuda-cases | pass | 0 | cuda_cases OK: 2291 cases as recorded (1295 device, 77 host, 726 error, 193 gap) |

`parity-gpu-tsan` was added after this run and run alone on the same tree
and package: pass, "parity OK: 2291 cases on cuda agree (2082 tensors
compared, 919 expected errors)". Its first run failed 76 linalg cases with
"Error in dlopen: libtorch_cuda_linalg.so": ThreadSanitizer's `dlopen`
needs LibTorch's directory on `LD_LIBRARY_PATH` as AddressSanitizer's does.

The first run with the `frontend-gpu` steps and `cuda-cases`: 19 front end
programs against their native twins on `cuda:0`, 64 comparisons, all of
bits (`cuda_bounds.txt` is empty), and no sanitizer report with the Iron
side under AddressSanitizer or ThreadSanitizer. 2291 parity cases: the
2215 of the run before and 76 twins that give a factory the test device.
The package was built by hand from the tree, without the CUDA toolkit;
cuDNN is off in it. The native sides were already built (they take 20 to
40 minutes per package the first time).

### 2026-12-23, the CUDA memory counters of #2498 (bridge ABI 17)

- compiler: ironc 9.0.0-alpha.dev.70+g2d8ac989 (2d8ac989 2026-12-23)
- package: libtorch-2.15.0-cu132-abi17 (bridge ABI 17, LibTorch 2.15.0+cu132 CUDA 13.2 toolkit none)
- device: NVIDIA GeForce RTX 4080, 580.105.08

| step | result | seconds | |
|---|---|---|---|
| gpu | pass | 79 | ml OK (--gpu) |
| gpu-asan | pass | 172 | ml OK (--gpu --asan) |
| gpu-tsan | pass | 168 | ml OK (--gpu --tsan) |
| backend-asan | pass | 63 | ml OK (--asan) |
| backend-tsan | pass | 7 | ml OK (--tsan) |
| parity-cpu | pass | 1933 | parity OK: 2215 cases on cpu agree (2301 tensors compared, 717 expected errors) |
| parity-gpu | pass | 2165 | parity OK: 2215 cases on cuda agree (2033 tensors compared, 894 expected errors) |
| parity-gpu-asan | pass | 257 | parity OK: 2215 cases on cuda agree (2033 tensors compared, 894 expected errors) |
| cuda-gaps | pass | 1 | cuda_gaps OK: 189 of 2215 cases give a value on the CPU and an error on cuda:0, all listed (3 cpu-generator, 8 no-cuda-kernel, 178 nvrtc-builtins) |

The first run with `gpu_memory` and `gpu_memory_threads`, in the `gpu`,
`gpu-asan` and `gpu-tsan` steps. The package was built by hand from the
tree, without the CUDA toolkit. `parity-cpu` and `parity-gpu` include the
compilation of the native side (about 30 minutes each on a shared
machine). The thread program gave one ThreadSanitizer report before its
lines in `tsan_libtorch.supp`, which state why it is not a race.

### 2026-12-23, main at 23c35224 with the change of #2451 (the first run with every step)

- compiler: ironc 9.0.0-alpha.dev.56+gc8b6af8c (c8b6af8c 2026-12-23)
- package: libtorch-2.15.0-cu132-abi11 (bridge ABI 11, LibTorch 2.15.0+cu132 CUDA 13.2 toolkit 13.0.88)
- device: NVIDIA GeForce RTX 4080, 580.105.08

| step | result | seconds | |
|---|---|---|---|
| gpu | pass | 66 | ml OK (--gpu) |
| gpu-asan | pass | 446 | ml OK (--gpu --asan) |
| gpu-tsan | pass | 132 | ml OK (--gpu --tsan) |
| backend-asan | pass | 53 | ml OK (--asan) |
| backend-tsan | pass | 8 | ml OK (--tsan) |
| parity-cpu | pass | 153 | parity OK: 2215 cases on cpu agree (2301 tensors compared, 717 expected errors) |
| parity-gpu | pass | 460 | parity OK: 2215 cases on cuda agree (2033 tensors compared, 894 expected errors) |
| parity-gpu-asan | pass | 360 | parity OK: 2215 cases on cuda agree (2033 tensors compared, 894 expected errors) |
| cuda-gaps | pass | 1 | cuda_gaps OK: 189 of 2215 cases give a value on the CPU and an error on cuda:0, all listed (3 cpu-generator, 8 no-cuda-kernel, 178 nvrtc-builtins) |

Before this change, on main at 3b6d9fe9: `gpu` and `parity-gpu` passed as
they were; the GPU programs had never run under a sanitizer. What the run
found: #2835 (178 cases raise on `cuda:0` for want of
`libnvrtc-builtins.so.13.2`; the parity test passed because native C++
raises the same), and the four needs of the sanitizer steps above. No
memory error, leak or race was reported in the bridge or in Iron code.

The run before it: 2026-12-12, bridge ABI 10 (#1518), `test_ml_gpu` and
`test_ml_parity_gpu` only.
