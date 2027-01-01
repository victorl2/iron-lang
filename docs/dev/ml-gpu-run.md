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
| `gpu` | the programs of `tests/integration/ml/gpu`, `repro.iron`, `checkpoint_errors.iron`, `param_groups.iron`, `tied.iron`, `hook_panic.iron`, `amp.iron`, `jit.iron`, `pickle.iron` and `node_hooks.iron` on `cuda:0`; `gpu/nvrtc.iron` (the operators LibTorch compiles on the device, against the CPU) once more against a copy of the package without `libnvrtc-builtins` (#2835); then, against a copy of the package without cuDNN's libraries (#2810), `cudnn_absent.iron`, `switches_gpu.iron`, `determinism.iron` and `gpu_train.iron` again | `test_ml_gpu` |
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
bound and the reason (one today: the input gradients of linear, bilinear,
bicubic and trilinear upsampling in `conv_more`, whose CUDA kernels add in
an order that varies; one Float32 ulp).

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
  The same holds for `libnvrtc.so.13`, which loads its builtins by name
  from its own directory: the `gpu` steps under a sanitizer run
  `gpu/nvrtc.iron` with LibTorch's directory on `LD_LIBRARY_PATH`, as the
  `frontend-gpu` steps run every program, and without it every operator
  compiled on the device returns the error of a package without the
  library (#2835).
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

Compiling needs `libnvrtc-builtins.so.13.2` beside LibTorch's
`libnvrtc.so.13`. LibTorch's archive does not hold it; `iron ml install
cu132` fetches it from NVIDIA's `nvidia-cuda-nvrtc` wheel (the `nvrtc`
line of `src/ml/libtorch.pin`) and records `nvrtc 13.2.86` in the
manifest. A package made by hand from the archive needs the same file in
its `libtorch/lib` (`pip3 download --no-deps nvidia-cuda-nvrtc==13.2.86`,
then `nvidia/cu13/lib/libnvrtc-builtins.so.13.2` of the wheel); without it
`gpu/nvrtc.iron` fails in the `gpu` steps and `cuda-gaps` reports about
180 cases. `iron ml status` with `IRON_ML_BACKEND` naming the package
says whether it is there. The `gpu` steps also run `gpu/nvrtc.iron`
against a copy of the package without the library, with a second empty
kernel cache: each of those operators must then return the short error
that names the library, not a value from a cached kernel.

## Records

### 2026-12-24, cuDNN in the cu132 package, #2810 and #2811 (bridge ABI 24)

- compiler: ironc 9.0.0-alpha.dev.97+gbdd40917 (the branch of #2901 on main at 8827ade9)
- package: libtorch-2.15.0-cu132-abi24 (bridge ABI 24, LibTorch 2.15.0+cu132 CUDA 13.2 toolkit none), installed by
  `iron ml install cu132` with the `cudnn 9.26.0.51` and `nvrtc 13.2.86` lines (LibTorch's archive and both of
  NVIDIA's wheels from their publishers; the bridge, built by hand without the CUDA toolkit, from a local mirror)
- device: NVIDIA GeForce RTX 4080, 580.105.08

| step | result | seconds | |
|---|---|---|---|
| gpu | pass | 143 | ml OK (--gpu) |
| gpu-asan | pass | 253 | ml OK (--gpu --asan) |
| gpu-tsan | pass | 384 | ml OK (--gpu --tsan) |
| backend-asan | pass | 87 | ml OK (--asan) |
| backend-tsan | pass | 7 | ml OK (--tsan) |
| frontend-gpu | pass | 141 | frontend OK (--gpu): 19 programs |
| frontend-gpu-asan | pass | 313 | frontend OK (--gpu --asan): 19 programs |
| frontend-gpu-tsan | FAIL (exit 1) | 724 | frontend FAIL: 2 (--gpu --tsan) |
| parity-cpu | pass | 240 | parity OK: 2317 cases on cpu agree (2355 tensors compared, 761 expected errors) |
| parity-gpu | pass | 250 | parity OK: 2317 cases on cuda agree (2412 tensors compared, 739 expected errors) |
| parity-gpu-asan | pass | 363 | parity OK: 2317 cases on cuda agree (2412 tensors compared, 739 expected errors) |
| parity-gpu-tsan | pass | 415 | parity OK: 2317 cases on cuda agree (2412 tensors compared, 739 expected errors) |
| cuda-gaps | pass | 0 | cuda_gaps OK: 12 of 2317 cases give a value on the CPU and an error on cuda:0, all listed (3 cpu-generator, 9 no-cuda-kernel) |
| cuda-cases | pass | 0 | cuda_cases OK: 2317 cases as recorded (1499 device, 79 host, 727 error, 12 gap) |

`frontend-gpu-tsan` failed on one ThreadSanitizer report in `autograd`,
a program this change does not touch: the message of an error raised on
the autograd device thread, read by the calling thread and freed by the
device thread when it dropped the last count of the exception (a count
inside libstdc++, which ThreadSanitizer does not see; the program had
passed the step in the run before). The line is added to
`gpu/tsan_libtorch.supp`, and the step run alone afterwards on the same
tree passed: "frontend OK (--gpu --tsan): 19 programs", no report. One
clean run does not show that the line is what made it pass, since the
report depends on timing.

The whole run once more on 2026-12-25, on the branch as it merged
(ironc 9.0.0-alpha.dev.108+g0c9a11be, on main at c578131d, which has the
tied tensors of #2839; both packages rebuilt for it), with that line:

| step | result | seconds | |
|---|---|---|---|
| gpu | pass | 189 | ml OK (--gpu) |
| gpu-asan | pass | 265 | ml OK (--gpu --asan) |
| gpu-tsan | pass | 383 | ml OK (--gpu --tsan) |
| backend-asan | pass | 97 | ml OK (--asan) |
| backend-tsan | pass | 7 | ml OK (--tsan) |
| frontend-gpu | pass | 775 | frontend OK (--gpu): 20 programs |
| frontend-gpu-asan | pass | 281 | frontend OK (--gpu --asan): 20 programs |
| frontend-gpu-tsan | pass | 434 | frontend OK (--gpu --tsan): 20 programs |
| parity-cpu | pass | 178 | parity OK: 2317 cases on cpu agree (2355 tensors compared, 761 expected errors) |
| parity-gpu | pass | 1708 | parity OK: 2317 cases on cuda agree (2412 tensors compared, 739 expected errors) |
| parity-gpu-asan | pass | 235 | parity OK: 2317 cases on cuda agree (2412 tensors compared, 739 expected errors) |
| parity-gpu-tsan | pass | 271 | parity OK: 2317 cases on cuda agree (2412 tensors compared, 739 expected errors) |
| cuda-gaps | pass | 0 | cuda_gaps OK: 12 of 2317 cases give a value on the CPU and an error on cuda:0, all listed (3 cpu-generator, 9 no-cuda-kernel) |
| cuda-cases | pass | 0 | cuda_cases OK: 2317 cases as recorded (1499 device, 79 host, 727 error, 12 gap) |

The front end has 20 programs since #2839 (`tied`). `frontend-gpu` and
`parity-gpu` include the compilation of their native sides.

The first run with cuDNN loaded: the package holds cuDNN 9.26.0.51, and
every program and case that picks cuDNN runs its kernels on both sides.
`gpu` runs `gpu/cudnn.iron`, then the package without cuDNN's libraries
(`gpu/cudnn_absent.iron`, `switches_gpu`, `determinism` and `gpu_train`
again) and the package with one of them missing (`cudnn_absent.iron`
again). 26 parity cases are new against the record before (2317, 2291
before): the 25 of cuDNN's own operators, compared bit for bit with native
C++ on `cuda:0`, and one of scaled dot-product attention; 2412 tensors
compared on the device (2363 before). `cuda_cases.tsv`: 1499 device
(1476), 79 host (77), 727 error (726). The one new error is
`cudnn_batch_norm.out`, whose case passes no bias and raises on both sides
(#2905 has the line).

What the run before this one, on the same package, found and what was
changed for it:

- `frontend-gpu` and its two sanitizer forms failed in `conv_more` only: a
  transposed convolution in three dimensions through cuDNN did not repeat
  between two processes, on the native side alone either. Both sides of
  `conv_more` now hold cuDNN to its deterministic algorithms. The other
  18 programs, `recurrent`, `attention`, `layers` and `modules` among
  them, agree as bits with cuDNN on, TF32 at its default on both sides.
- The input gradient of trilinear upsampling in the same program differed
  by one Float32 ulp between the sides, in the same places every run. It
  is not the binding: in one process, 40 rounds of the same call gave two
  results (18 rounds unlike the first), with cuDNN and without, by where
  the buffers lay; and without cuDNN the bilinear line differed once in
  three runs of the step on unchanged main. The four upsampling gradients
  are the first line of `frontend/cuda_bounds.txt`.
- `cuda-cases` failed until the record was rewritten for the 26 new cases.

### 2026-12-24, NVRTC's builtins in the package (#2835, bridge ABI 19)

- compiler: ironc 9.0.0-alpha.dev.97+gaaafd119 (the tree of #2835 on main at 7d2348f2)
- package: libtorch-2.15.0-cu132-abi19 (bridge ABI 19, LibTorch 2.15.0+cu132 CUDA 13.2 toolkit none), installed by
  `iron ml install cu132` with the `nvrtc 13.2.86` line (LibTorch's archive and NVIDIA's wheel from their
  publishers; the bridge, built by hand without the CUDA toolkit, from a local mirror)
- device: NVIDIA GeForce RTX 4080, 580.105.08

| step | result | seconds | |
|---|---|---|---|
| gpu | pass | 164 | ml OK (--gpu) |
| gpu-asan | FAIL (exit 1) | 566 | ml FAIL: 1 |
| gpu-tsan | pass | 384 | ml OK (--gpu --tsan) |
| backend-asan | pass | 110 | ml OK (--asan) |
| backend-tsan | pass | 8 | ml OK (--tsan) |
| frontend-gpu | pass | 184 | frontend OK (--gpu): 19 programs |
| frontend-gpu-asan | pass | 328 | frontend OK (--gpu --asan): 19 programs |
| frontend-gpu-tsan | FAIL (exit 1) | 407 | frontend FAIL: 2 (--gpu --tsan) |
| parity-cpu | pass | 189 | parity OK: 2291 cases on cpu agree (2354 tensors compared, 738 expected errors) |
| parity-gpu | pass | 162 | parity OK: 2291 cases on cuda agree (2363 tensors compared, 738 expected errors) |
| parity-gpu-asan | pass | 256 | parity OK: 2291 cases on cuda agree (2363 tensors compared, 738 expected errors) |
| parity-gpu-tsan | pass | 223 | parity OK: 2291 cases on cuda agree (2363 tensors compared, 738 expected errors) |
| cuda-gaps | pass | 0 | cuda_gaps OK: 12 of 2291 cases give a value on the CPU and an error on cuda:0, all listed (3 cpu-generator, 9 no-cuda-kernel) |
| cuda-cases | pass | 0 | cuda_cases OK: 2291 cases as recorded (1476 device, 77 host, 726 error, 12 gap) |

Two steps failed in the run and passed alone afterwards on the same tree
with the test scripts corrected, nothing else changed:

- `frontend-gpu-tsan`: "frontend OK (--gpu --tsan): 19 programs", 417 s.
  The 16 steps of `frontend/dtypes` whose kernels are compiled on the
  device were errors on the Iron side and values on the native side:
  `run_frontend.sh` gave the loader LibTorch's directory under
  AddressSanitizer only, and ThreadSanitizer's `dlopen` needs it as much
  (`libnvrtc` loads its builtins by name).
- `gpu-asan`: "ml OK (--gpu --asan)", 649 s. The CPU training run of
  `repro.iron` reported 512 bytes leaked from `pthread_setspecific` under
  `mkl_serv_set_num_threads_local`: the thread-local block of an MKL
  worker thread that `gpu/lsan_libtorch.supp` names under another MKL
  function. The line is added there. The step had passed in a run of the
  same day that was stopped at `frontend-gpu`.

That stopped run is where `frontend-gpu` failed first, as it should: 16
lines of `frontend/cuda_errors.txt` named steps that are no longer errors
on the device. They are removed, as are the 181 `nvrtc-builtins` lines of
`gpu/cuda_gaps.txt`.

Against the run before: the 181 parity cases that raised on `cuda:0` for
want of `libnvrtc-builtins.so.13.2` give values there and agree with native
C++ bit for bit (2363 tensors compared on `cuda:0`, 2082 before; 738
expected errors, 919 before, and 738 on the CPU). `cuda_cases.tsv`: 1476
device (1295), 12 gap (193). Read against the CPU run, the 281 tensors of
those 181 cases are equal bit for bit for 191 and within 5.3e-16 of the
largest value for the other 90. `gpu/nvrtc.iron` ran in the three `gpu`
steps in both package states; cuDNN is off in this package.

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
