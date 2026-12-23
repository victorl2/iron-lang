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
install cpu`), and a visible device. It takes about 25 minutes on an
RTX 4080 once the native side of the parity test is built (20 to 40 minutes
more per package the first time).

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
| `parity-cpu` | the parity cases on the CPU, kept for `cuda-gaps` | `test_ml_parity` |
| `parity-gpu` | the parity cases against native C++ on `cuda:0` | `test_ml_parity_gpu` |
| `parity-gpu-asan` | the same with the Iron side under AddressSanitizer | `test_ml_parity_gpu_asan` |
| `cuda-gaps` | `tests/integration/ml/gpu/cuda_gaps.py`: no case gives a value on the CPU and an error on `cuda:0` but those `cuda_gaps.txt` names | none: it needs the outputs of both parity runs |

The ctest tests exit 77 (skipped, which ctest counts as passed) without a
CUDA package or a device, so they are harmless in the suite and say nothing
there. `gpu_run.sh` counts a skipped step as failed.

## What the sanitizer steps need

- **`protect_shadow_gap=0`** in `ASAN_OPTIONS`: the CUDA driver maps memory
  where AddressSanitizer reserves its shadow gap, and CUDA does not start
  without it ("out of memory" from `cudaGetDeviceCount`). The scripts set
  it; a user who builds a CUDA program with AddressSanitizer must too.
- **LibTorch's directory on `LD_LIBRARY_PATH`** for the parity program
  under AddressSanitizer: `libtorch_cuda.so` loads `libtorch_cuda_linalg.so`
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

### 2026-12-23, 3b6d9fe9 (the first run with every step)

To be replaced by the record of the run (see the pull request).
