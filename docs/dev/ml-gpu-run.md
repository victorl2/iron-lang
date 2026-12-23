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
install cpu`), and a visible device. The CUDA package must hold cuDNN
(`iron ml status` with `IRON_ML_BACKEND=cu132` prints `cudnn: 9.26.0.51`):
a package installed before bridge ABI 20 has none, and `gpu/cudnn.iron`
fails on it. It took 28 minutes on an RTX 4080 with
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
| `gpu` | the programs of `tests/integration/ml/gpu`, `repro.iron`, `checkpoint_errors.iron`, `param_groups.iron` and `hook_panic.iron` on `cuda:0`; then, against a copy of the package without cuDNN's libraries (hard links in the test's own directory), `cudnn_absent.iron`, `switches_gpu.iron`, `determinism.iron` and `gpu_train.iron` again | `test_ml_gpu` |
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
- **LibTorch's directory on `LD_LIBRARY_PATH`** for the GPU programs
  under either sanitizer, for the same reason: cuDNN's front library loads
  the rest of cuDNN by name, and without it the bridge finds them missing
  and turns cuDNN off, so `cudnn.iron` and the outputs that print the
  cuDNN state fail. `run_ml_tests.sh` sets it, to the copy without cuDNN
  for the second pass.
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

### 2026-12-24, cuDNN in the cu132 package, #2810 and #2811 (bridge ABI 20)

- compiler: ironc 10.0.0-alpha, built from 1a8ea21d (the branch of #2901)
- package: libtorch-2.15.0-cu132-abi20 (bridge ABI 20, LibTorch 2.15.0+cu132 CUDA 13.2 toolkit 13.2.51), cuDNN 9.26.0.51 from NVIDIA's wheel
- device: NVIDIA GeForce RTX 4080, 580.105.08

| step | result | seconds | |
|---|---|---|---|
| gpu | pass | 380 | ml OK (--gpu) |
| gpu-asan | pass | 501 | ml OK (--gpu --asan) |
| gpu-tsan | pass | 346 | ml OK (--gpu --tsan) |
| backend-asan | pass | 73 | ml OK (--asan) |
| backend-tsan | pass | 6 | ml OK (--tsan) |
| parity-cpu | pass | 3684 | parity OK: 2241 cases on cpu agree (2302 tensors compared, 740 expected errors) |
| parity-gpu | pass | 4045 | parity OK: 2241 cases on cuda agree (2082 tensors compared, 895 expected errors) |
| parity-gpu-asan | pass | 709 | parity OK: 2241 cases on cuda agree (2082 tensors compared, 895 expected errors) |
| cuda-gaps | pass | 1 | cuda_gaps OK: 189 of 2241 cases give a value on the CPU and an error on cuda:0, all listed (3 cpu-generator, 8 no-cuda-kernel, 178 nvrtc-builtins) |

The first run with cuDNN loaded. `gpu` runs `gpu/cudnn.iron`, then the
same package without cuDNN's libraries (`gpu/cudnn_absent.iron` and three
programs again); `parity-gpu` runs the 25 cases of cuDNN's own operators
bit for bit against native C++. In the run on 1a8ea21d, `parity-gpu-asan`
failed on LeakSanitizer reports only: indirect leaks in
`cudnn_frontend::ExecutionPlan_v8`, LibTorch's cache of cuDNN plans, which
the parity program did not suppress. With `run_parity.sh` reading
`gpu/lsan_libtorch.supp` (1ed94e45, nothing else changed) the step passed
as above. The run before it, on 4ff3260c (ABI 18), gave the reports that
the new lines of `lsan_libtorch.supp` and `tsan_libtorch.supp` state; none
was in the bridge or in Iron code. The machine was shared and at its
thermal limit: every step ran on two processors at the lowest priority,
so the seconds are not comparable with the records below.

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
