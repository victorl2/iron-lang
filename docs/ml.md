# The `ml` module

`import ml` gives Iron programs tensors and automatic differentiation backed
by [LibTorch](https://docs.pytorch.org/cppdocs/), the C++ distribution of
PyTorch. The module is experimental. Its operators are generated from
LibTorch's own schemas, with an inventory of every upstream overload (see
[Operators](#operators)); the
[design note](plans/2026-12-08-libtorch-stdlib-design.md) has the reasons
behind the native boundary, the ownership model and the backend packages.

<!-- doctest-skip: building installs the ml backend (LibTorch), see "Installing a backend" -->
```iron
import ml

func main() {
    match Ml.from_floats([1.0, 2.0, 3.0], [3], MlDevice.cpu()) {
        MlResult.Ok(x) -> {
            val leaf = x.requires_grad_()
            match x.mul_tensor(x) {
                MlResult.Ok(sq) -> {
                    match sq.sum() {
                        MlResult.Ok(total) -> {
                            val err = total.backward()
                            match total.item() {
                                MlResult.Ok(v) -> println("sum of squares {v.to_float()}")   // 14
                                MlResult.Err(e) -> println(e.to_string())
                            }
                        }
                        MlResult.Err(e) -> println(e.to_string())
                    }
                }
                MlResult.Err(e) -> println(e.to_string())
            }
            val g = x.grad()            // [2, 4, 6]
        }
        MlResult.Err(e) -> println(e.to_string())
    }
}
```

## Installing a backend

`iron check`, `iron fmt` and the editor work with `import ml` straight away:
the module's declarations ship with the compiler. Building or running a
program that imports `ml` needs a backend package: the C++ bridge compiled
against a pinned LibTorch, with LibTorch itself. It is installed on first
use: the first `iron build`, `iron run` or `iron test` of such a program
downloads it, and later builds use it.

<!-- unreleased -->
```text
iron: `import ml` needs the ml backend package (LibTorch 2.15.0 cpu, 129 MB, bridge ABI 34); it is not installed, so it is installed now
iron: ml backend cpu (auto: no NVIDIA driver found)
iron: downloading the ml bridge (iron 8.0.0-alpha, linux-x86_64, cpu)
iron: downloading LibTorch 2.15.0 cpu for linux-x86_64, 129 MB, once
iron: unpacking LibTorch 2.15.0 cpu ...
iron: ml backend cpu installed in /home/you/.iron/ml/libtorch-2.15.0-cpu-abi34 (prebuilt bridge)
```
<!-- /unreleased -->
<!-- released:
```text
iron: `import ml` needs the ml backend package (LibTorch 2.15.0 cpu, 129 MB, bridge ABI 11); it is not installed, so it is installed now
iron: ml backend cpu (auto: no NVIDIA driver found)
iron: downloading the ml bridge (iron 8.0.0-alpha, linux-x86_64, cpu)
iron: downloading LibTorch 2.15.0 cpu for linux-x86_64, 129 MB, once
iron: unpacking LibTorch 2.15.0 cpu ...
iron: ml backend cpu installed in /home/you/.iron/ml/libtorch-2.15.0-cpu-abi11 (prebuilt bridge)
```
-->

Each `downloading` line is followed by the URL and a progress bar.

<!-- unreleased -->
Two downloads make a package, three for a CUDA package, each checked
before it is used:
<!-- /unreleased -->
<!-- released:
Two downloads make a package, each checked before it is used:
-->

<!-- unreleased -->
- the bridge, a few megabytes, from the GitHub release of the compiler's
  own version (`iron-ml-bridge-<version>-<host>-<flavor>-abi<N>.tar.gz`),
  checked against the `.sha256` published with it;
- LibTorch, from PyTorch's own URL in `lib/ml/libtorch.pin`, checked
  against the SHA-256 pinned there. Iron does not redistribute it;
- for `cu132`, cuDNN 9.26.0.51 (the build PyTorch 2.15.0+cu132 itself
  requires), NVIDIA's `nvidia-cudnn-cu13` wheel from PyPI, where NVIDIA
  publishes it, checked against the SHA-256 pinned in the same file. Its
  libraries go beside LibTorch's in `libtorch/lib`, and NVIDIA's licence
  beside them as `libtorch/cudnn-License.txt`; the manifest records
  `cudnn 9.26.0.51`. See [cuDNN](#cudnn) for what it changes;
- for `cu132`, the builtins of NVRTC 13.2.86, from NVIDIA's
  `nvidia-cuda-nvrtc` wheel on PyPI, where NVIDIA publishes it, checked
  against the SHA-256 pinned in the same file. LibTorch's archive holds
  `libnvrtc.so.13`, which compiles the CUDA kernels of some operators on
  the device, and not the library it loads to do so; the wheel's NVRTC is
  the archive's (the same build id), and only `libnvrtc-builtins.so.13.2`
  is taken from it, into `libtorch/lib`, with NVIDIA's licence beside it
  as `libtorch/nvrtc-License.txt`; the manifest records `nvrtc 13.2.86`.
  See [Operators compiled on the
  device](#operators-compiled-on-the-device).

cuDNN is NVIDIA's software under the [NVIDIA cuDNN Software License
Agreement](https://docs.nvidia.com/deeplearning/cudnn/latest/reference/eula.html),
and the install says so before it downloads it. Iron does not redistribute
it either: the agreement lets an application ship cuDNN's runtime
libraries only inside an application with "material additional
functionality", "only accessed by your application", under terms
"consistent with" the agreement, and forbids using cuDNN in a way that
would make it subject to an open source licence. A toolchain's release
that anyone may download and build on meets none of that cleanly, so each
installation fetches cuDNN from NVIDIA's own channel, exactly as LibTorch
is fetched from PyTorch's.

NVRTC is NVIDIA's software under the [End User License Agreement of the
CUDA Toolkit](https://docs.nvidia.com/cuda/eula/index.html), and the
install says so before it downloads it. Iron does not redistribute it
either: the agreement lists `libnvrtc-builtins.so` as distributable only
as part of an application with material additional functionality, which a
toolchain's release that anyone may download and build on does not meet
cleanly, so each installation fetches it from NVIDIA's own channel,
exactly as LibTorch is fetched from PyTorch's.
<!-- /unreleased -->
<!-- released:
- the bridge, a few megabytes, from the GitHub release of the compiler's
  own version (`iron-ml-bridge-<version>-<host>-<flavor>-abi<N>.tar.gz`),
  checked against the `.sha256` published with it;
- LibTorch, from PyTorch's own URL in `lib/ml/libtorch.pin`, checked
  against the SHA-256 pinned there. Iron does not redistribute it.
-->

<!-- unreleased -->
All of them are kept in `~/.iron/cache/downloads` (`$IRON_CACHE_DIR/downloads`),
where an interrupted download is resumed, and unpacked into
`~/.iron/ml/libtorch-<version>-<flavor>-abi<N>` through a staging directory
that is renamed into place, so a failed or interrupted install leaves
nothing half-done. Builds that start at the same time install once: the
others wait for it. Nothing besides `curl` (or `wget`), `tar` and `unzip`
(or `bsdtar` or Python) is needed: no CMake, C++ compiler or CUDA toolkit.

| Host | Flavor | LibTorch | Archive |
| --- | --- | --- | --- |
| Linux x86-64 | `cpu` | 2.15.0 | `libtorch-shared-with-deps-2.15.0+cpu.zip` (C++11 ABI, glibc 2.28), 129 MB |
| Linux x86-64 | `cu132` | 2.15.0 | `libtorch-shared-with-deps-2.15.0+cu132.zip` (CUDA 13.2), 2.0 GB, `nvidia_cudnn_cu13-9.26.0.51-py3-none-manylinux_2_27_x86_64.whl` (cuDNN 9.26.0.51), 519 MB, and `nvidia_cuda_nvrtc-13.2.86-py3-none-manylinux2010_x86_64.manylinux_2_12_x86_64.whl` (NVRTC 13.2.86), 47 MB |
| macOS arm64 | `cpu` | 2.15.0 | `libtorch-macos-arm64-2.15.0.zip` (macOS 14 or later), 114 MB |
<!-- /unreleased -->
<!-- released:
Both are kept in `~/.iron/cache/downloads` (`$IRON_CACHE_DIR/downloads`),
where an interrupted download is resumed, and unpacked into
`~/.iron/ml/libtorch-<version>-<flavor>-abi<N>` through a staging directory
that is renamed into place, so a failed or interrupted install leaves
nothing half-done. Builds that start at the same time install once: the
others wait for it. Nothing besides `curl` (or `wget`), `tar` and `unzip`
(or `bsdtar` or Python) is needed: no CMake, C++ compiler or CUDA toolkit.

| Host | Flavor | LibTorch | Archive |
| --- | --- | --- | --- |
| Linux x86-64 | `cpu` | 2.15.0 | `libtorch-shared-with-deps-2.15.0+cpu.zip` (C++11 ABI, glibc 2.28), 129 MB |
| Linux x86-64 | `cu132` | 2.15.0 | `libtorch-shared-with-deps-2.15.0+cu132.zip` (CUDA 13.2), 2.0 GB |
| macOS arm64 | `cpu` | 2.15.0 | `libtorch-macos-arm64-2.15.0.zip` (macOS 14 or later), 114 MB |
-->

### Choosing the flavor

The first of these that is set chooses the package:

1. `--ml-backend=<flavor>` on `iron build`, `iron run` or `iron test`;
2. the `IRON_ML_BACKEND` environment variable;
3. `backend` in the `[ml]` table of `iron.toml`:

   ```toml
   [ml]
   backend = "cu132"
   ```

4. otherwise `auto`.

A flavor is `cpu`, a CUDA flavor pinned for the host (`cu132`), or `auto`:
the CUDA flavor when an NVIDIA driver new enough for it is installed (CUDA
13.0 or later for `cu132`, which is driver 580 or later; the driver is asked
through `libcuda`, so no CUDA toolkit is needed), else `cpu`. The first
install says which flavor was chosen and why, and `iron ml status` says it
any time. `--ml-backend` and `IRON_ML_BACKEND` also take a path (anything
containing `/`): a package directory used as it is and never installed into
(a mismatched LibTorch version there is only a warning).

<!-- unreleased -->
The compiler checks the package's `manifest.txt` before every build: the
bridge ABI, the operator table digest, the host, the flavor, the
LibTorch version and, for a CUDA flavor, the versions of cuDNN and of
NVRTC's builtins must be this compiler's. A package that does not fit, for
example one left by an older compiler, is reinstalled. The manifest also
records the CUDA version the package was built for, the CUDA toolkit used,
the target triple, the C++ standard library ABI, the compiler, the library
paths and where the bridge came from.
<!-- /unreleased -->
<!-- released:
The compiler checks the package's `manifest.txt` before every build: the
bridge ABI, the operator table digest, the host, the flavor and the
LibTorch version must be this compiler's. A package that does not fit, for
example one left by an older compiler, is reinstalled. The manifest also
records the CUDA version the package was built for, the CUDA toolkit used,
the target triple, the C++ standard library ABI, the compiler, the library
paths and where the bridge came from.
-->

### Commands and offline use

<!-- unreleased -->
```sh
iron ml status                  # the selected flavor and why, its cuDNN and NVRTC builtins, the installed packages
iron ml install                 # install the selected flavor now
iron ml install cu132           # install a given flavor (or auto)
iron ml install --force         # reinstall
iron ml remove cu132            # remove a package and its cached downloads
iron ml remove                  # remove every package in ~/.iron/ml
```
<!-- /unreleased -->
<!-- released:
```sh
iron ml status                  # the selected flavor and why, the installed packages
iron ml install                 # install the selected flavor now
iron ml install cu132           # install a given flavor (or auto)
iron ml install --force         # reinstall
iron ml remove cu132            # remove a package and its cached downloads
iron ml remove                  # remove every package in ~/.iron/ml
```
-->

`--offline` (on `iron build`, `iron run` and `iron test`) or
`IRON_OFFLINE=1` turns automatic downloads off, for the C toolchain and
runtime bundles as well. A missing package is then an error that names the
command to run:

<!-- unreleased -->
```text
error: `import ml` needs the ml backend package (LibTorch 2.15.0 cpu, bridge ABI 34, linux-x86_64), and there is none in /home/you/.iron/ml/libtorch-2.15.0-cpu-abi34; downloads are off (--offline or IRON_OFFLINE)
  install it with: iron ml install cpu
    (or select another with --ml-backend, IRON_ML_BACKEND or [ml] backend in iron.toml)
  `iron check` and the editor work without the backend.
```
<!-- /unreleased -->
<!-- released:
```text
error: `import ml` needs the ml backend package (LibTorch 2.15.0 cpu, bridge ABI 11, linux-x86_64), and there is none in /home/you/.iron/ml/libtorch-2.15.0-cpu-abi11; downloads are off (--offline or IRON_OFFLINE)
  install it with: iron ml install cpu
    (or select another with --ml-backend, IRON_ML_BACKEND or [ml] backend in iron.toml)
  `iron check` and the editor work without the backend.
```
-->

### Development builds

A compiler built from a checkout has no published bridge of its own
version, or one built from other operator tables. Its first ml build then
says so and builds the bridge from source against the downloaded LibTorch
archive, which takes a few minutes and needs CMake 3.18 or later and a C++20
compiler (and the CUDA toolkit for a CUDA flavor). `iron ml install
--from-source` does the same on request. See
[Building the bridge](#building-the-bridge) below.

### Where the program finds LibTorch

An executable links the bridge from the package and records the package's
`lib` directory as its run path; the bridge in turn finds LibTorch relative
to itself (`$ORIGIN/../libtorch/lib`, `@loader_path` on macOS). The program
therefore runs from any directory, and a copied binary runs as long as the
package stays installed at the same path. Shipping a program to another
machine means installing the same package there; bundling LibTorch next to
the executable is not done yet. `iron build --target` for another target and
Windows are not supported yet and say so.

## API

All names start with `Ml` or are `Tensor`, because imported names share one
namespace.

### Results and errors

Everything LibTorch can reject returns `MlResult[T]`, which is `Ok(T)` or
`Err(MlError)`. An operation with no value (`backward`, `Ml.synchronize`)
returns `MlError?`, null on success. <!-- unreleased -->The C++ exception is
caught in the bridge and arrives as a value; none crosses into Iron.
<!-- /unreleased --><!-- released: Nothing in the module panics on a
LibTorch error: the C++ exception is caught in the bridge and arrives as a
value. -->

<!-- unreleased -->
These calls have no error in their type, and stop the program with a panic
that carries the message when they fail:

- `MlModule.new(name)`: the name is empty, or the backend is out of memory.
- `MlSequential.new()`, `MlOutputArchive.new()`, `Tensor.grad()` and the
  lists of a module
  (`parameters()`, `named_parameters()`, `buffers()`, `named_buffers()`,
  `named_modules()` and their variants): the backend is out of memory.
  A null `Tensor.grad()` means that there is no gradient.
- The four mode guards (see [Autograd](#autograd)): the guard could not be
  made.
- A [host view](#moving-data-in-and-out) read outside its elements.

The ones that make something panic too when the installed bridge is of
another ABI. A panic in a function the program gives to `ml` (a hook, a
loss closure, a dataset) stops the program, as any panic does.
<!-- /unreleased -->

`MlError` has `kind: MlErrorKind`, `op` (for example `"Tensor.matmul"`) and
`message` (LibTorch's message without its C++ backtrace). The kinds follow
LibTorch's exception types: `Torch`, `Index`, `Value`, `Type`,
`NotImplemented`, `OutOfMemory`, and three the bridge raises itself:
`InvalidArgument` (for example sizes that do not match the values),
`Backend` (a bridge whose ABI does not match the compiler) and
`DeviceUnavailable`.

### Devices, element types and options

`MlDevice.cpu()` and `MlDevice.cuda(index)` name a device; `device.to_string()`
gives `cpu` or `cuda:0`. Requesting CUDA with a CPU package, with no visible
GPU, or with an index past the last device returns a `DeviceUnavailable`
error. `Ml.cuda_is_available()`, `Ml.cuda_device_count()` and
`Ml.cuda_device_name(index)` describe the devices; `Ml.synchronize(device)`
waits for queued GPU work (needed when timing). `Ml.backend_kind()` is `cpu`
or `cuda`, and `Ml.backend_version()` the LibTorch build (`2.15.0+cpu`).

<!-- unreleased -->
The `cu132` package runs cuDNN: it installs cuDNN's libraries beside
LibTorch's (see [cuDNN](#cudnn)).
<!-- /unreleased -->
<!-- released:
LibTorch's CUDA archive ships the front library of cuDNN without the
engine libraries it loads on first use, so a cuDNN operation (a convolution
on a GPU, for example) would end the process. When the bridge loads and
those libraries cannot be found, it turns cuDNN off and LibTorch runs its
own CUDA kernels instead; installing cuDNN 9 where the dynamic loader finds
it (`libcudnn_graph.so.9`) turns it back on.
-->

<!-- unreleased -->
The operators LibTorch compiles on the device at their first use (`prod`,
`det`, `lgamma`, the `special_` functions) work on a GPU as on the CPU:
the `cu132` package installs the library that compilation needs (see
[Operators compiled on the device](#operators-compiled-on-the-device)).
<!-- /unreleased -->

What happens on a GPU, checked on an RTX 4080 with the `cu132` package:

- **Mixed devices.** An operation on tensors of two devices, a module on
  one device given an input on the other, and a loss of two devices are
  `Torch` errors that name both devices. Nothing is moved for you.
- **A module and its optimizer.** `to(device)` moves a module's parameters
  and buffers in place, so an optimizer made before the move still steps
  the same tensors. Its own state does not move: an Adam, Adagrad or
  RMSprop optimizer that has already taken a step returns a device
  mismatch error from every later `step()`. Move the model first, then
  make the optimizer, as in PyTorch.
- **Out of memory.** An allocation the GPU cannot hold is an `OutOfMemory`
  error. The tensors the program holds stay valid, and once it drops
  some of them the next allocation succeeds.
- **An index out of range.** On the CPU, an index past the end
  (`embedding`, `index_select`, a class in `cross_entropy_loss`) is an
  `Index` error at the call. On CUDA the kernel checks it on the device:
  the call returns `Ok`, a later call returns `CUDA error: device-side
  assert triggered`, and so does every CUDA call after it for the rest of
  the process (CPU tensors still work). Check indices on the CPU first
  when they come from outside the program.
- **Pinned memory.** `t.pin_memory()` copies a CPU tensor into
  page-locked memory, and `MlTensorOptions`'s `pin_memory` makes a factory
  do it; `is_pinned()` tells. `to_device_with` with `non_blocking` set
  starts the copy of a pinned tensor to the GPU without waiting for it. A
  dataset may return pinned tensors from its worker tasks.

<!-- unreleased -->
**GPU memory.** LibTorch takes memory from the CUDA driver in blocks and
keeps a block when its tensor is dropped, for the next allocation, so
`nvidia-smi` shows more than the tensors hold. A program reads both
numbers, in bytes, for a CUDA device:

| Iron | Upstream | |
|---|---|---|
| `Ml.cuda_memory_allocated(device)` | `torch.cuda.memory_allocated` | what the tensors on the device hold now |
| `Ml.cuda_memory_reserved(device)` | `torch.cuda.memory_reserved` | what the allocator holds from the driver now: the tensors and the blocks it keeps |
| `Ml.cuda_max_memory_allocated(device)`, `Ml.cuda_max_memory_reserved(device)` | `torch.cuda.max_memory_allocated`, `max_memory_reserved` | the largest value of each since the process started or the last reset |
| `Ml.cuda_reset_peak_memory_stats(device)` | `torch.cuda.reset_peak_memory_stats` | both peaks start again from the current values |
| `Ml.cuda_empty_cache()` | `torch.cuda.empty_cache` | the blocks no tensor holds go back to the driver, on every device |

The four counters return `MlResult[Int]`, the other two an `MlError?` that
is null on success. All of them fail with `DeviceUnavailable` with a CPU
package, with no visible GPU or for an index past the last device, and the
five that take a device with `InvalidArgument` for `MlDevice.cpu()`. Before
the first CUDA tensor of the process the counters are 0, and reading them
starts no CUDA work. They count LibTorch's allocator only: the CUDA
context and the libraries' own workspaces (several hundred MiB in
`nvidia-smi`) are not in them.
Any thread may call them while other threads make and drop tensors, the
first CUDA tensor of the process included.

A 1024 by 1024 `Float32` tensor adds 4194304 bytes to the allocated
counter and gives them back when it is dropped; the reserved counter stays
until `Ml.cuda_empty_cache()`. A training loop that leaks nothing holds
the same allocated and reserved bytes at step 100 and at step 10,000, so a
long-running program can log `Ml.cuda_memory_allocated` from time to time
and see a leak long before the device is full. Emptying the cache makes
room for another process; it does not make this one faster, since the next
allocation asks the driver again.

<!-- doctest-skip: building installs the ml backend (LibTorch) -->
```iron
import ml

func main() {
    val gpu = MlDevice.cuda(0)
    match Ml.cuda_memory_allocated(gpu) {
        MlResult.Ok(bytes) -> println("allocated: {bytes} bytes")
        MlResult.Err(e) -> println(e.to_string())
    }
    match Ml.cuda_memory_reserved(gpu) {
        MlResult.Ok(bytes) -> println("reserved: {bytes} bytes")
        MlResult.Err(e) -> println(e.to_string())
    }
    val err = Ml.cuda_empty_cache()
    if err != null {
        println(err.to_string())
    }
}
```
<!-- /unreleased -->

`MlDtype` lists LibTorch's element types (`Float32`, `Float64`, `Float16`,
`BFloat16`, `Int8`, `Int16`, `Int32`, `Int64`, `UInt8`, `Bool`,
`Complex64`, `Complex128`, and `Other` for the rest); `dtype_name()` gives
LibTorch's name for any of them. `MlLayout` and `MlMemoryFormat` name
layouts and memory formats.

`MlScalar` is an operator's number argument or result (upstream `Scalar`):
`MlScalar.int(3)`, `MlScalar.float(0.5)` or `MlScalar.bool(true)`, read back
with `to_float()`, `to_int()`, `to_bool()` or `to_string()`.

`MlQScheme` is the quantization scheme `Ml.qscheme` returns:
`PerTensorAffine`, `PerChannelAffine`, `PerTensorSymmetric`,
`PerChannelSymmetric` or `PerChannelAffineFloatQParams`.

`MlTensorOptions` carries the element type, layout, device and pinning of a
tensor a factory makes; each field null takes LibTorch's default.
`MlTensorOptions.of(dtype, device)` and the `with_dtype`, `with_device` and
`with_layout` builders cover the usual cases.

`MlGenerator.new(device, seed)` makes a random number generator of its own
(a copy of the device's default generator, reseeded), for the operators
that take one; `Ml.manual_seed(seed)` seeds the default generators.
<!-- unreleased -->
It returns `MlError?`: an error means that a generator was not seeded (a
CUDA device that cannot be used), so what follows does not repeat from the
seed.
<!-- /unreleased -->

### Moving data in and out

| Function | Result |
| --- | --- |
| `Ml.from_floats(values: [Float], sizes, device)` | a `Float64` tensor holding a copy of `values` |
| `Ml.from_float32s(values: [Float32], sizes, device)` | a `Float32` tensor |
| `Ml.from_ints(values: [Int], sizes, device)` | an `Int64` tensor |
| `Ml.from_bools(values: [Bool], sizes, device)` | a `Bool` tensor |
| `to_floats()`, `to_float32s()`, `to_ints()`, `to_bools()` | `MlResult` of a new list, row-major, converted from any element type and copied from any device |
| `host_floats()`, `host_float32s()`, `host_ints()`, `host_bools()` | `MlResult` of a zero-copy view |

A host view (`MlFloatView`, `MlFloat32View`, `MlIntView`, `MlBoolView`)
reads a CPU tensor of exactly its element type in place: `len()` and
`get(i)` (an index out of range panics, as for a list). The view holds its
own reference to the tensor, so the storage stays alive as long as the view
does, even after every `Tensor` it came from is gone. A source that is not
contiguous is read through a contiguous copy, and the view's `copied` field
says so. A view of the wrong element type or of a tensor on a GPU is an
`InvalidArgument` error; convert with `to_dtype` or `to(MlDevice.cpu())`
first.

### Tensor basics

These are written by hand in `src/stdlib/ml.iron`:

| Method | Result |
| --- | --- |
| `defined()`, `dim()`, `numel()`, `sizes()`, `strides()`, `storage_offset()`, `is_contiguous()` | shape and layout |
| `is_alias_of(other)` | whether the two share storage |
| `device()`, `dtype()`, `dtype_name()` | placement and element type |
| `requires_grad()` | the autograd flag (`requires_grad_()` sets it) |
| `backward()` | `MlError?` |
| `grad()` | `Tensor?`: the accumulated gradient, null before a backward pass |
| `to(device)` | a copy on another device |

`Ml.live_tensors()` counts the native handles alive and is meant for tests.

## Operators

Every other operation is generated from the schemas of the pinned LibTorch
release by `src/ml/gen/ml_ops.py` into `src/stdlib/ml_ops.iron` (Iron), the
bridge sources `src/ml/bridge/iron_ml_ops_*.cpp` and their C declarations.
Each bridge entry calls LibTorch's typed operator (`at::_ops::add_Tensor`),
so compiling the bridge checks every signature against the headers.

`ironc check` and `ironc build` compile only the generated declarations a
program can reach: those whose name appears in the program (or in
`stdlib/ml.iron`), and what they name in turn. The rest of
`ml_ops.iron` is left out, line breaks kept, so sites and diagnostics
point where they would with the whole file, and a misspelled operator
gets the same "did you mean" help (`src/analyzer/ml_prune.c`). The
module files (`ml_nn.iron` and the others) are pruned the same way, with
one more rule: a kept interface keeps every object that implements it,
because an interface value's C and the copy and thread rules depend on
all of its implementors. `ironc check` then leaves out the bodies of the
implementors' methods that nothing calls, their constructors among them.
The
language server keeps the whole file for completion, hover and go to
definition.

### Names

Iron has no overloading and no default arguments, so each upstream overload
gets its own name and its optional arguments move into an options object:

- the name is the operator's name, then its overload name in lower case:
  `add.Tensor` is `add_tensor`, `add.Scalar` is `add_scalar`,
  `sum.dim_IntList` is `sum_dim_intlist`; an overload with no name keeps
  the operator's (`matmul`, `sum`);
- in-place overloads end with the underscore: `add_.Tensor` is
  `add_tensor_`, `relu_` stays `relu_`; out variants end in `_out` and take
  the output tensors as arguments (`add_out(other, out)`);
- an overload with defaulted arguments has a short form with only the
  required ones and a `_with` form taking an options object that holds the
  rest, initialised to the upstream defaults by `defaults()`:

  ```iron
  var o = MlSumDimIntlistOpOptions.defaults()
  o.keepdim = true
  val s = x.sum_dim_intlist_with([0], o)
  ```

  The options object is `Ml` plus the name in camel case plus `OpOptions`
  (`MlAllcloseOpOptions`); `Op` keeps it apart from the options of a module
  (`MlLinearOptions` is `MlLinear`'s, `MlLinearOpOptions` is `Ml.linear_with`'s). The element type, layout, device and pinning group
  of a factory is one `MlTensorOptions` (`Ml.zeros_with(sizes, options)`), or
  the `tensor` field of a larger options object;
- an overload with a method variant is a `Tensor` method; the others are
  static functions of `Ml` (`Ml.zeros`, `Ml.cat`). A first argument named
  `self` that is not the receiver is `self_arg`;
- names that are Iron keywords are renamed: `var` is `variance`, `copy` is
  `copy_from` (and arguments get `_arg`).

A name collision stops the generator, so names do not change silently when
upstream adds an overload.

### Types

| Upstream | Iron |
| --- | --- |
| `Tensor`, `Tensor?` | `Tensor`, `Tensor?` |
| `Tensor[]`, `Tensor?[]` | `[Tensor]`, `[Tensor?]` |
| `int`, `SymInt`, their lists and optionals | `Int`, `[Int]`, `Int?`, `[Int]?` (symbolic sizes are concrete) |
| `float`, `float?`, `float[]?` | `Float`, `Float?`, `[Float]?` |
| `bool`, `bool?`, `bool[N]` | `Bool`, `Bool?`, `[Bool]` |
| `str`, `str?` | `String`, `String?` |
| `Scalar`, `Scalar?`, `Scalar[]` | `MlScalar`, `MlScalar?`, `[MlScalar]` |
| `ScalarType`, `Layout`, `MemoryFormat`, `Device` (and optionals) | `MlDtype`, `MlLayout`, `MlMemoryFormat`, `MlDevice` |
| `Generator?` | `MlGenerator?` |

Results are `MlResult[Tensor]`, a tuple of tensors (`max_dim` gives
`MlResult[(Tensor, Tensor)]`), `MlResult[[Tensor]]`, `MlResult[Bool]`,
`MlResult[Int]`, `MlResult[Float]`, `MlResult[MlScalar]`,
`MlResult[MlDtype]`, `MlResult[MlQScheme]`, or `MlError?` for an overload
with no result. A `SymBool` result is a `Bool` (an unbacked symbolic value
is an error). A tuple that mixes tensors with numbers is an Iron tuple of
`Tensor`, `Float` and `Int` (`MlResult[(Tensor, Tensor, Int, Int)]`); one
that holds a tensor list is a generated object with a field per element,
named after the schema's results (`Ml.histogramdd` returns
`MlResult[MlHistogramddResult]` with `hist` and `bin_edges`), because a
tuple holding a list can be taken apart only where it is made (manual
2.4). An in-place or out overload returns the tensor it wrote (the same
storage).

<!-- unreleased -->
### Checked arguments

An operator gets the arguments as LibTorch's kernels take them, and
LibTorch's own checks report a bad one. Where a kernel uses an argument as
an index without checking it, the bridge checks it before the call (a
`check` line of `src/ml/gen/policy.txt`). LibTorch's CTC kernels read
`log_probs` at each target label, so a target label of
`Ml.ctc_loss_tensor`, `Ml.ctc_loss_intlist` or `MlCTCLoss` outside
`[0, classes)` (the size of the last dimension of `log_probs`) is an
`InvalidArgument` error that names the label, where native LibTorch
reads outside the tensor (a loss computed from other memory, or a
crash). The labels a row's target length does not count are padding and
are not looked at, as upstream ignores them. The other losses that take
class indices (`nll_loss`, `nll_loss2d`, `cross_entropy_loss`,
`multi_margin_loss`, `multilabel_margin_loss`, their forms and their
modules) refuse a label outside the classes in LibTorch itself, as an
`Index` or `Torch` error.
<!-- /unreleased -->

### Inventory and coverage

`src/ml/gen/inventory.tsv` lists every overload LibTorch 2.15.0 registers
(its `RegistrationDeclarations.h`: 3110 schemas), with the upstream schema,
variants, module, autograd formula and tags, and a status:

<!-- unreleased -->
| Status | Count | Meaning |
| --- | --- | --- |
| `verified` | 2214 | declared in Iron and compared with native C++ by a parity case |
| `generated` | 36 | declared in Iron; the bridge compiles against the typed operator |
| `handwritten` | 4 | bound by `ml.iron` (`dim`, `numel`, `storage_offset`, `is_contiguous`) |
| `deferred` | 0 | every type maps and the bridge entry is compiled, but `policy.txt` leaves it undeclared (none now) |
| `adapter` | 0 | a type the generator cannot map yet (none now) |
| `skipped` | 856 | outside the public C++ API (names starting with `_`), or skipped by `policy.txt` with a reason: the six `set` overloads taking a `Storage` and `record_stream` (Iron has no `Storage` or `Stream` type) |
<!-- /unreleased -->
<!-- released:
| Status | Count | Meaning |
| --- | --- | --- |
| `verified` | 2192 | declared in Iron and compared with native C++ by a parity case |
| `generated` | 58 | declared in Iron; the bridge compiles against the typed operator |
| `handwritten` | 4 | bound by `ml.iron` (`dim`, `numel`, `storage_offset`, `is_contiguous`) |
| `deferred` | 0 | every type maps and the bridge entry is compiled, but `policy.txt` leaves it undeclared (none now) |
| `adapter` | 0 | a type the generator cannot map yet (none now) |
| `skipped` | 856 | outside the public C++ API (names starting with `_`), or skipped by `policy.txt` with a reason: the six `set` overloads taking a `Storage` and `record_stream` (Iron has no `Storage` or `Stream` type) |
-->

The declared set is chosen in `src/ml/gen/policy.txt`, which now declares
every overload whose types map (`enable *`). Declaring them costs a program
nothing for the operators it does not call: the compiler drops functions
nothing reaches (#1123). What remains is the front end reading the
declarations: the ml acceptance program builds in about 3.2 s with every
overload declared, against 0.5 s with the earlier subset of 644 and
13.4 s for all of them before unused functions were dropped.

### Regenerating

```sh
python3 src/ml/gen/ml_ops.py generate   # after editing policy.txt or parity_cases.txt
python3 src/ml/gen/ml_ops.py check      # no diff with the checked-in files
python3 src/ml/gen/ml_ops.py stats      # the totals above
python3 src/ml/gen/ml_ops.py refresh --native-functions F --derivatives F --registrations F
```

`refresh` rereads the upstream schemas when the pin moves (it needs PyYAML);
`src/ml/gen/upstream.pin` names the two upstream files with their SHA-256,
and `RegistrationDeclarations.h` comes from the LibTorch archive itself.
Builds never run the generator: its outputs are checked in.

## Autograd

`src/stdlib/ml_autograd.iron` binds the parts of LibTorch's autograd that are
not schema operators:

| Iron | Upstream |
| --- | --- |
| `t.backward()`, `t.backward_with(MlBackwardOptions)` | `Tensor::backward(gradient, retain_graph, create_graph, inputs)` |
| `Ml.grad(outputs, inputs)`, `Ml.grad_with(outputs, inputs, MlGradOptions)` | `torch::autograd::grad`; one `Tensor?` per input |
| `t.grad()`, `t.set_grad(g)` | `Tensor::grad()`, `mutable_grad() = g` |
| `t.grad_fn_name()` | `grad_fn()->name()`, null for a leaf |
| `Ml.is_grad_enabled()`, `Ml.set_grad_enabled(on)` | `GradMode` |
| `Ml.is_inference_mode_enabled()` | `InferenceMode::is_enabled` |
| `Ml.is_anomaly_enabled()`, `Ml.set_anomaly_enabled(on, check_nan)` | `AnomalyMode` |
| `MlNoGradGuard.new()`, `MlGradModeGuard.new(on)` | `NoGradGuard`, `AutoGradMode` |
| `MlInferenceModeGuard.new(on)`, `MlAnomalyGuard.new(check_nan)` | `InferenceMode`, `DetectAnomalyGuard` |

`MlBackwardOptions.defaults()` and `MlGradOptions.defaults()` hold upstream's
defaults: no supplied gradient, `retain_graph` null (it follows
`create_graph`), `create_graph` false, every leaf, `allow_unused` false. A
second-order derivative takes the first with `create_graph` set:

<!-- doctest-skip: building installs the ml backend (LibTorch) -->
```iron
var o = MlGradOptions.defaults()
o.create_graph = true
match Ml.grad_with([y], [x], o) {
    MlResult.Ok(g) -> { /* g[0] is dy/dx, differentiable again */ }
    MlResult.Err(e) -> println(e.to_string())
}
```

A guard is a `nocopy` object. It sets its mode on the thread that makes it,
and its `drop` restores the mode it found there. Guards are dropped at the
end of their scope, the innermost first, and also on an early return. The
modes belong to a thread, as upstream's do, so a guard has to be dropped on
the thread that made it. Dropped on another thread it restores nothing (that
thread's modes are not the ones it changed) and is only freed.

<!-- unreleased -->
`new()` of the four mode guards returns the guard and has no error to
return. A guard the backend could not make (it is out of memory, or its
bridge is of another ABI) would leave gradients as they were with nothing
to show for it, so it is a panic.
<!-- /unreleased -->

### Hooks and custom functions

| Iron | Upstream |
| --- | --- |
| `t.register_hook(hook) -> MlResult[Int]`, `t.remove_hook(id)` | `Tensor::register_hook`, `Tensor::remove_hook` |
| `threadsafe interface MlFunction`, `Ml.apply(f, inputs)` | `torch::autograd::Function<T>`, `T::apply` |
| `MlAutogradContext` | `AutogradContext` |

A hook is a `threadsafe func(Tensor) -> MlResult[Tensor?]`. It gets the
tensor's gradient whenever one is computed, and a non-null result replaces
that gradient. The tensor must require a gradient.

A custom function is an object implementing `MlFunction`:

<!-- doctest-skip: building installs the ml backend (LibTorch) -->
```iron
threadsafe object Cube impl MlFunction {
    readonly func forward(ctx: MlAutogradContext, inputs: [Tensor]) -> MlResult[[Tensor]] {
        val e = ctx.save_for_backward([inputs[0]])
        ...  // return Ok([x^3])
    }
    readonly func backward(ctx: MlAutogradContext, grads: [Tensor?]) -> MlResult[[Tensor?]] {
        ...  // ctx.saved() is Ok([x]); return Ok([3 x^2 * grads[0]])
    }
}

val ys = Ml.apply(Cube(), [x])
```

- `forward` runs during `Ml.apply`, on that thread, with gradients off, as
  upstream's does.
- `backward` gets one gradient per output and returns one per input, null
  for none. It gets null for an output whose gradient is undefined, but
  only after `ctx.set_materialize_grads(false)`; otherwise that gradient
  is zeros.
- Values other than tensors are fields of the object, as upstream's extra
  `apply` arguments are.
- `MlAutogradContext` provides `save_for_backward` and `saved`,
  `mark_dirty`, `mark_non_differentiable`, `set_materialize_grads`,
  `needs_input_grad`, and typed `saved_data` setters and getters:
  `set_int` and `int`, `set_float` and `float`, `set_bool` and `bool`,
  `set_string` and `string`. A getter returns null for a missing key or a
  value of another type.
- The context is `nocopy` and lent to one call. Returning it or capturing
  it in a closure that outlives the call is `E0286`. The bridge also
  refuses any use outside that call (`InvalidArgument`), and refuses the
  calls that belong to the other half: `saved` and `needs_input_grad` are
  for backward, the others for forward.
- `Ml.apply` keeps its own copy of `f` (`f.copy()`), and the caller's value
  stays usable. A threadsafe object holds only `val`s and `shared` handles,
  so the copy shares every `shared` field with the caller's value. State
  that `backward` should share with the caller belongs in a `shared` field.

**Threads.** Hooks and `backward` run where LibTorch's autograd engine runs
them: on the thread that called `backward` (or `Ml.grad`) for CPU tensors,
and on LibTorch's own device thread for GPU tensors. That is why a hook is a
`threadsafe func` and `MlFunction` a `threadsafe interface`: they may run on
another thread than the one that registered them, and on several at once
when several threads run backward over graphs sharing one hook. To count or
collect from a hook, capture a `shared Mutex[T]`.

<!-- unreleased -->
**Tasks that share a tensor or a model.** LibTorch lets any number of threads
read a tensor and has no lock for one that changes it: two tasks that call
`t.add_scalar_(..)` on one tensor lose updates. The compiler refuses it
(`E0379`, section 6.9 of the manual) when a task changes a tensor that the
code beside it, or another task, uses. What counts as a change:

- an operator that ends in `_`, the `out` of one that takes it, `MlInit`;
- `set_grad`, `zero_grad`, `register_hook`, `Ml.clip_grad_norm`;
- `step` of an optimizer, of a scheduler and of a gradient scaler, for the
  tensors it was made of;
- `train`, `eval`, `to`, `load` and `load_from` of a module;
- `forward` of an `MlBatchNorm` layer, which updates its running statistics,
  of an `MlInstanceNorm` made with `track_running_stats`, and of an
  `MlEmbeddingBag` made with a `max_norm`, also when the layer is in an
  `MlSequential` or is called through `MlLayer`. The compiler does not know
  whether `eval()` was called, so this holds for inference too: give each task
  a model of its own, or keep it in a `Mutex`.

Everything else reads. Tasks may run `forward` of one model at once, and
`backward` of losses of one model: LibTorch adds up the gradients of a
parameter under a lock of its own. `backward` beside code that clears, sets or
reads those gradients, or changes the parameters (`zero_grad`, `grad`, `step`),
is refused. A loss computed under an `MlNoGradGuard`, or from a `detach()`, adds to
nothing. A view (`narrow`, `detach`, `reshape`), the
tensors of `parameters()` and a copy of a `Tensor` are the tensor they came
from; `clone()` makes another.

To share a tensor that changes, keep it in a `Mutex[Tensor]` and use it while
the guard is alive, or send it on a `Channel` and do not use it after that.

A function value counts as what it captured: running one that changes a
tensor changes it, wherever the value was stored, returned or sent.

The locks have to keep the tensor in one place. These are refused as well:

- one tensor in two locks, when two tasks then use one lock each, and a lock
  that is replaced by another one while tasks use it;
- a loss sent on a channel whose receiver runs `backward` while the sender
  clears the gradients, and a tensor that a task passes on from one channel to
  another and then uses;
- a function that makes a tensor, puts it in a lock or sends it, and hands it to
  another place too, when both are then used at once.

What a hook on a gradient changes is changed by the `backward` that runs it.

The compiler does not see a first hook of an `MlNode`, or a post-accumulate hook
of a leaf, that is registered while another thread runs a `backward` that
reaches it. The program must order those itself.

It refuses some programs that are correct, because it does not see what keeps
the two sides apart: tasks that each change their own part of one tensor
(`chunk`, `narrow`), tensors that tasks get from one list with `pop()`, a
tensor that two threads pass back and forth over two channels, one that is
changed first and then put behind a lock, a lock that a function picks from a
list by a computed index or that is behind an interface, handles that a
`while` awaits (`for h in hs` is followed), two parameters of a function that
could be one tensor, and a tensor that is used only while an unrelated `Mutex` is
locked. Give each task a tensor of its own
(`clone()`) and join the results, or pass the lock itself to the function.
<!-- /unreleased -->

The bridge keeps a hook until it is removed, and a function until its graph
node is freed. Either is released on the thread that frees it, which may be
another thread than the one that made it. A LibTorch device thread was not
started by the Iron runtime, so the C glue adopts it (`iron_thread_adopt`)
before any Iron code runs there. That registers the thread so its
stack-scope number and cached generation slots are given back when it
exits. The rest of the runtime's per-thread state (the thread id behind the
`Mutex` holder check, arenas) is made lazily on any thread.

**Errors and panics.** An error a hook or `backward` returns ends the
backward. `backward()` or `Ml.grad` then returns an error with the
callback's kind, the outer operation's name, and the callback's
`op: message` as its message. An error from `forward` is `Ml.apply`'s. The
callback has returned before the bridge throws, so no C++ exception crosses
Iron frames. A panic in a hook or in `backward`, a failed run-time check
included, stops the program as any panic does (section 7.5), on whatever
thread it runs.

<!-- unreleased -->
A hook or a custom function that cannot run at all, because the runtime
could not register the thread LibTorch calls it on, is an error of the same
kind: `backward()`, `Ml.grad` or `Ml.apply` returns a `Backend` error, and
no gradient is passed on as if the hook had kept it.
<!-- /unreleased -->

**Re-entrancy.**
- A hook may remove itself: the running call finishes, and the hook is not
  called again.
- A hook or `backward` may run another backward or another `Ml.apply`.
  The engine runs them with gradients off, as upstream does, so a hook
  that builds a graph of its own turns gradients on for it with an
  `MlGradModeGuard.new(true)`. The guard is dropped when the hook returns.
- Removing an id that was never registered, or a negative one, is an
  error. Removing a hook that was already removed does nothing, as
  upstream.

<!-- unreleased -->
**Hooks on the graph.** Besides a tensor's gradient, a hook can watch a node
of the graph, a leaf after its gradient is accumulated, and the end of a
backward:

| Iron | Upstream |
| --- | --- |
| `t.grad_fn() -> MlResult[MlNode?]`, `node.name()`, `node.next_functions()` | `grad_fn()`, `Node::name`, `Node::next_edges` |
| `node.register_hook(hook) -> MlResult[Int]`, `node.remove_hook(id)` | `Node::add_post_hook`, `del_post_hook` |
| `node.register_prehook(hook) -> MlResult[Int]`, `node.remove_prehook(id)` | `Node::add_pre_hook` |
| `t.register_post_accumulate_grad_hook(hook) -> MlResult[Int]`, `t.remove_post_accumulate_grad_hook(id)` | `Tensor.register_post_accumulate_grad_hook` of PyTorch |
| `Ml.queue_callback(callback)` | `Engine::queue_callback` |

- A node's hook runs after the node, with the gradients it computed for its
  inputs and the ones it was given:
  `threadsafe func([Tensor?], [Tensor?]) -> MlResult[[Tensor?]?]`. A
  pre-hook runs before it, with the ones it is given. Null in a list is an
  undefined gradient.
- `Ok(null)` keeps the gradients. A list replaces what the node computed
  (or, for a pre-hook, what it is given). It has as many gradients, null
  where they were null, each of the same sizes, element type and device;
  any other is an `InvalidArgument` error of the backward.
- Hooks of a node run in the order they were registered, each with what the
  one before it returned. A backward calls the hooks a node has when it
  gets there: one added or removed by a hook of that run counts from the
  next.
- A post-accumulate hook is for a leaf that requires a gradient. `t.grad()`
  is the new total when it runs, so it can step that parameter alone or
  free its gradient (`t.set_grad(null)`) before the backward ends. `Ml.grad`
  accumulates nothing and does not run it.
- `Ml.queue_callback` works inside a hook or a custom `backward` only. The
  callback runs when every gradient of that backward is there, before
  `backward()` returns, and its error is the backward's.
- They run on the threads described above, and all of them are `threadsafe
  func`s. Register a node's first hook before a backward reaches the node
  from another thread: LibTorch reads its list of hooks without a lock.
- `grad_fn()` is null for a leaf. It is an error for a view autograd has
  lost track of (made with grad mode off, its base then changed in place).
  Tasks may register hooks on the same tensor or node at the same time.
- What a hook captured is let go when the hook is removed, with no lock of
  the library held, so its `drop` blocks may take the program's locks.
- A hook that captures its own node, or a tensor whose graph holds it,
  keeps both alive until the hook is removed.

This takes one step per parameter as soon as its gradient is complete:

<!-- doctest-skip: building installs the ml backend (LibTorch) -->
```iron
val id = w.register_post_accumulate_grad_hook(func(t: Tensor) -> MlError? {
    val off = MlNoGradGuard.new()
    val g = t.grad()
    if g != null {
        match t.add_tensor_with_(g, MlAddTensorOpOptions(MlScalar.float(-0.1))) {
            MlResult.Ok(stepped) -> {}
            MlResult.Err(e) -> return e
        }
    }
    return t.set_grad(null)
})
```

Not bound, and listed as missing in the inventory: `setup_context`-style
functions. C++ modules have no forward hooks.
<!-- /unreleased -->
<!-- released:
Not bound yet, and listed as missing in the inventory: hooks on a `grad_fn`
node (pre- and post-hooks), post-accumulate-grad hooks,
`Engine::queue_callback`, and `setup_context`-style functions. C++ modules
have no forward hooks.
-->

## Serialization

`src/stdlib/ml_serialize.iron` reads and writes LibTorch's own archives, so a
file written by a C++ program with `torch::serialize::OutputArchive` or
`torch::save` reads in Iron, and the other way round:

| Iron | Upstream |
| --- | --- |
| `MlOutputArchive.new()` | `OutputArchive` |
| `write_tensor(key, t)`, `write_buffer(key, t)` | `write(key, tensor, is_buffer)` |
| `write_int`, `write_float`, `write_bool`, `write_string` | `write(key, IValue)` |
| `write_archive(key, child)` | `write(key, OutputArchive&)` |
| `save_to(path)` | `save_to(filename)` |
| `MlInputArchive.load_from(path)`, `load_from_to(path, device)` | `InputArchive::load_from(filename, device)` |
| `keys()`, `read_tensor`, `read_buffer`, `try_read_tensor`, `read_archive` | `keys()`, `read`, `try_read` |
| `read_int`, `read_float`, `read_bool`, `read_string` | `read(key, IValue&)`; a value of another kind is a `Type` error |
| `Ml.save_tensors(path, ts)`, `Ml.load_tensors(path)` | `torch::save` / `torch::load` of a `std::vector<Tensor>` |

Modules and optimizers write and read the same archives.

**Writing a file.** `save_to` (of an archive, a module, an optimizer or a
sampler) and `Ml.save_tensors` write to a temporary file beside the target
(`<path>.tmp.<pid>.<n>`), flush it to the disk and rename it over the
target. A save that fails, on a full disk for example, is an error: it
leaves no partial file, and a file that was already at the path is as it
was. A target that exists and is not a regular file (a device, a pipe) is
written in place. The top directory inside the file is `archive`, as in an
archive LibTorch saves to a stream.

**Reading a file.** `MlInputArchive.load_from` and `load_from_to`, every
`load_from` and `Ml.load_tensors` first compare the bytes of each stored
record (tensors are stored records) with the CRC-32 the file holds for it.
A file with damaged bytes is an error that names the record:

```text
MlInputArchive.load_from: the archive model.pt is damaged: the record archive/data/0 has the checksum 66ff97a3, and the archive says a30975b8
```

LibTorch does not make this check itself, and would load the damaged
tensor as other numbers. A record written with checksums turned off (its
entry holds 0) is not checked.
<!-- unreleased -->
A record may be larger than 4 GiB, and what follows it is read and checked
as well.

### Files torch.save wrote

A model trained in Python usually leaves its weights as `torch.save` of a
`state_dict`, not as a TorchScript archive. `Ml.pickle_load(path)` reads
such a file with LibTorch's `torch::pickle_load` and gives the value as an
`MlIValue` (see TorchScript below for its accessors):

<!-- doctest-skip: building installs the ml backend (LibTorch) -->
```iron
import ml

func main() {
    // Saved in Python (a dict: LibTorch does not read the OrderedDict
    // state_dict() returns):
    //   torch.save(dict(model.state_dict()), "weights.pt")
    match Ml.pickle_load_to("weights.pt", MlDevice.cpu()) {
        MlResult.Ok(v) -> {
            match v.to_tensor_dict() {
                MlResult.Ok(entries) -> {
                    for e in entries {
                        println("{e.name} has {e.tensor.numel()} values")
                    }
                }
                MlResult.Err(err) -> println(err.to_string())
            }
        }
        MlResult.Err(err) -> println(err.to_string())
    }
}
```

| Iron | Upstream |
| --- | --- |
| `Ml.pickle_load(path)` | `torch::pickle_load`; Python's `torch.load(path)` |
| `Ml.pickle_load_to(path, device)` | `torch.load(path, map_location=device)` |
| `Ml.pickle_save(path, value)` | `torch::pickle_save`; Python reads it with `torch.load` |
| `MlIValue.tensor_dict(entries)` | a `Dict[str, Tensor]` (a `state_dict`) of `MlNamedTensor`s |

What reads:
- tensors of every element type, with their sizes, strides and storage
  offset; tensors that shared a storage in Python share one after loading
  (a view of a saved tensor is still a view of it);
- a `state_dict` saved as a dict, `torch.save(dict(model.state_dict()))` (`to_tensor_dict` gives its entries in their order; copy
  them into the parameters and buffers of the same model built in Iron with
  `copy_` under `MlNoGradGuard`);
- an optimizer's `state_dict` (Int keys, nested dicts, tuples, None), and
  lists, tuples and dicts of numbers, strings, Bools, None and tensors.

Values of no common type load as `List[Any]` and `Dict[str, Any]`, as
`torch.load` makes them; `MlIValue.list` and `MlIValue.dict` build them the
same way.

What does not read, and is an error:
- `torch.save(model.state_dict())` itself: `state_dict()` returns an
  `OrderedDict`, which LibTorch's unpickler reads as None; the message says
  to save `dict(model.state_dict())`. An empty `OrderedDict` inside another
  value is the one case with no error: it loads as None, because LibTorch
  drops what it was;
- the legacy format (`torch.save(..., _use_new_zipfile_serialization=False)`,
  or a file from PyTorch before 1.6): its message says to save it again with
  the default;
- objects of Python classes, such as `torch.save(model)` of a whole
  `nn.Module`: LibTorch has no Python to rebuild them (the message names the
  class); save the `state_dict` instead, or script the model;
- a TorchScript archive (load it with `MlScriptModule.load`);
- a file whose stored records do not match their checksums, checked first,
  as for `MlInputArchive`, whose tensors state more bytes than their
  record holds, or whose sparse tensors have an index past their size;
- a value that contains itself, or is nested more than 1000 levels deep
  (`pickle_save` refuses to write one too). A file made to harm can still
  end the process: LibTorch's unpickler frees what it had read of a very
  deep value by recursion when a later part of the file is wrong. Load
  files you trust, as with `torch.load`;
- tensors saved on CUDA, loaded with `pickle_load` by a CPU package:
  `pickle_load_to(path, MlDevice.cpu())` reads them, as `map_location` does.

`pickle_load` puts each tensor on the device it was saved on, as
`torch.load(path)` does. For a file saved on CUDA whose tensors share a
storage it reads the file a second time, because LibTorch's unpickler moves
each tensor by itself; `pickle_load_to` reads once and moves a storage once.

`pickle_save` writes through a temporary file renamed over the target, as
the archives are. The tests read files PyTorch 2.15.0 wrote
(`tests/integration/ml/fixtures/make_pickle_fixtures.py`) and compare every
value with what `torch.load` printed for them, on the CPU and on `cuda:0`
(`pickle.iron pytorch`); `pickle.iron checks` covers the errors and saving;
`frontend/pickle` compares saving and reading with `torch::pickle_save` and
`torch::pickle_load` in C++ bit for bit.
<!-- /unreleased -->

<!-- unreleased -->
## TorchScript

`src/stdlib/ml_jit.iron` runs a model trained elsewhere: a module scripted
(`torch.jit.script`) or traced (`torch.jit.trace`) in Python and saved
with `torch.jit.save`, loaded with LibTorch's `torch::jit::load`. It is the
usual way a model trained in Python reaches a native program; the model's
code travels in the file, so Iron needs no description of its layers.

<!-- doctest-skip: building installs the ml backend (LibTorch) -->
```iron
import ml

func main() {
    // Saved in Python:
    //   torch.jit.save(torch.jit.script(model), "model.pt")
    match MlScriptModule.load_to("model.pt", MlDevice.cpu()) {
        MlResult.Ok(model) -> {
            val e = model.eval()
            val guard = MlNoGradGuard.new()
            match Ml.from_float32s([Float32(0.5), Float32(-1.0), Float32(2.0), Float32(0.25)], [1, 4], MlDevice.cpu()) {
                MlResult.Ok(x) -> {
                    match model.forward_tensors([x]) {
                        MlResult.Ok(y) -> println("a prediction of {y.numel()} values")
                        MlResult.Err(err) -> println(err.to_string())
                    }
                }
                MlResult.Err(err) -> println(err.to_string())
            }
        }
        MlResult.Err(err) -> println(err.to_string())
    }
}
```

| Iron | Upstream |
| --- | --- |
| `MlScriptModule.load(path)`, `load_to(path, device)` | `torch::jit::load(filename)`, `torch::jit::load(filename, device)` |
| `forward(inputs)`, `run_method(name, inputs)` | `forward(std::vector<IValue>)`, `run_method(name, args...)` |
| `forward_tensors(ts)` | `forward({ts...}).toTensor()` |
| `method_names()`, `has_method(name)` | `get_methods()`, `find_method(name)` |
| `attr(name)`, `hasattr(name)`, `setattr(name, v)` | the same |
| `parameters()`, `named_parameters()`, `buffers()`, `named_buffers()` | the same (`recurse` true) |
| `named_children()`, `named_modules()` | `named_children()`, `named_modules()` without the module itself |
| `train()`, `eval()`, `set_training(on)`, `is_training()` | `train(on)`, `eval()`, `is_training()` |
| `to(device)`, `to_dtype(dtype)` | `to(device)`, `to(dtype)` |
| `save(path)` | `save(filename)` |
| `clone()`, `deepcopy()` | the same |
| `freeze()`, `optimize_for_inference()` | `torch::jit::freeze`, `torch::jit::optimize_for_inference`, each of a deep copy |
| `type_name()` | `type()->name()->qualifiedName()` |
| `Ml.set_graph_executor_optimize(on)`, `Ml.graph_executor_optimize()` | `torch::jit::setGraphExecutorOptimize`, `getGraphExecutorOptimize` |

A method takes and returns `MlIValue` (upstream `c10::IValue`): None, a
Bool, an Int, a Double (Iron `Float`), a String, a Tensor, a tuple, a list
or a dict of these.

| Iron | Upstream |
| --- | --- |
| `MlIValue.none()`, `from_bool`, `from_int`, `from_double`, `from_string`, `from_tensor` | `IValue()`, `IValue(v)` |
| `MlIValue.tuple(items)`, `list(items)`, `dict(keys, values)`, `tensor_list(ts)` | `ivalue::Tuple::create`, `c10::List`, `c10::Dict` |
| `kind()` (`MlIValueKind`), `is_none`, `is_bool`, `is_int`, `is_double`, `is_string`, `is_tensor`, `is_tuple`, `is_list`, `is_generic_dict` | `isNone()`, ... `isGenericDict()` |
| `to_bool`, `to_int`, `to_double`, `to_string_ref`, `to_tensor` | `toBool()`, `toInt()`, `toDouble()`, `toStringRef()`, `toTensor()` |
| `to_tuple()`, `to_list()`, `to_tensor_list()`, `to_generic_dict()` | `toTupleRef().elements()`, `toList()`, `toTensorList()`, `toGenericDict()` |
| `to_tensor_dict()` | a `Dict[str, Tensor]` as `[MlNamedTensor]` |
| `tag_kind()`, `type_str()`, `to_string()` | `tagKind()`, `type()->annotation_str()`, `operator<<` |

A value of another kind is a `Type` error (`to_int` of a String names
both). A list has one element type, as `c10::List` does: its items' types
unify (tensors of any sizes make a `List[Tensor]`), items with no common
type make a `List[Any]` (what `torch.load` makes of a Python list), and an
empty list is a `List[Tensor]`. Dict keys are Strings, Ints, Doubles,
Bools or tensors of one type; values unify the same way. The order of a
dict is its insertion order, as in Python.

What a method does is the archive's code: inputs its schema refuses (their
number, a type) are errors with TorchScript's message, and grad mode is
the thread's, so a forward under `MlNoGradGuard` records no graph. The
parameters of a loaded module are ordinary tensors: they take gradients,
and an optimizer over `parameters()` trains the module, whose `save`
writes a file `torch.jit.load` in Python reads. Tasks that use one
`MlScriptModule` or `MlIValue` share it under a lock. Copies of an
`MlScriptModule` share the module, as upstream's `Module` does (it is a
reference): a submodule from `named_children` changes the parent's,
and `clone()` and `deepcopy()` make a module of their own with copies of
its values, keeping which of them alias each other (a weight two
submodules share stays one tensor). The parameters of such a copy are
leaves that require gradients as the module's do, so the copy trains on
its own. Upstream's `clone` and `deepcopy` copy with autograd recording:
made with grad mode on, their parameters are results computed from the
original's, and training the copy adds to the original's gradients. It
also shares the weights of a submodule whose class defines `__getstate__`.

`to_dtype` converts the floating point and complex parameters and buffers
and their gradients, as PyTorch's `Module.to` does, and takes only such
types; an integer buffer (a step count, indices) keeps its type and its
digits. LibTorch's C++ `Module::to(dtype)` converts those too.

A method can return a list that contains itself. Such a value, and one
nested more than 1000 levels deep, prints as `<GenericList that contains
itself>`, and a module that holds one is an `InvalidArgument` error of
`save`, `clone`, `deepcopy` and `freeze`: upstream's recursion over it
ends the process.

**Files.** `load` and `load_to` check the archive's stored records against
their checksums first, as `MlInputArchive` does, so a damaged file is an
error that names the record. A missing file, a file that is not a zip
archive, and a zip archive that is not a TorchScript module (`torch.save`
of a `state_dict` is a pickle, not a module) are `Torch` errors with
LibTorch's message; `load_to` a CUDA device with the CPU package is
`DeviceUnavailable`. `save` writes through a temporary file renamed over
the target, as the archives do.

**Inference.** `freeze()` turns parameters and attributes into constants of
the methods and optimizes them; the module must be in evaluation mode.
It freezes a deep copy and leaves the module as it was. Upstream's
`torch::jit::freeze` (and Python's `torch.jit.freeze`) changes the
attribute lists of the module it is given: after it, a scripted LSTM's
weights in `_flat_weights` are no longer its parameters, and training the
original module gives them no gradient, without an error.
`optimize_for_inference()` also works on a copy.
Folding (a convolution and the batch norm after it, for example) can
change the last bits of a result. TorchScript's executor optimizes a
method after its first runs and can fuse operations there, whose results
can differ in the last bits from the first runs'; a program that needs
every run to take one path turns it off with
`Ml.set_graph_executor_optimize(false)`, for the whole process.

Checked against PyTorch 2.15.0: `tests/integration/ml/fixtures/make_jit_fixtures.py`
scripts and traces modules with PyTorch, saves them in `fixtures/`, loads
them back with `torch.jit.load` and prints what every method returns;
`jit.iron pytorch` runs the same archives and must print the same lines,
on the CPU and on `cuda:0`. `frontend/jit.iron` runs an LSTM in PyTorch's
random initialization (forward, a training step's gradients, a frozen
copy) against the same through `torch::jit::load` in C++, bit for bit,
and each side loads the file the other saved.
<!-- /unreleased -->

## Modules

`src/stdlib/ml_nn.iron` binds `torch::nn::Module` and the common built-in
layers. A built-in layer is upstream's own C++ class, so a layer made in
Iron after `Ml.manual_seed(s)` has the parameters the same layer made in
C++ after `torch::manual_seed(s)`, and its archive has the same layout.

| Iron | Upstream |
| --- | --- |
| `MlModule.new(name)` | `Module(name)` |
| `register_parameter(name, t)`, `register_parameter_with(name, t, requires_grad)`, `register_buffer`, `register_module` | the same |
| `parameters()`, `named_parameters()`, `own_parameters()`, `buffers()`, `named_buffers()`, `parameter(name)`, `buffer(name)` | `parameters(recurse)`, `named_parameters`, ... |
| `named_children()`, `named_modules()` | `named_children()`, `named_modules("", false)` |
| `train()`, `eval()`, `set_training(on)`, `is_training()` | `train(on)`, `eval()`, `is_training()` |
| `to(device)`, `to_dtype(dtype)`, `zero_grad()` | `to`, `zero_grad(true)` |
| `save(archive)`, `load(archive)`, `save_to(path)`, `load_from(path)` | `save`, `load`, `torch::save` / `torch::load` of a module |
| `to_string()` | `operator<<` |

<!-- unreleased -->
A tensor registered under two names is listed once. When one tensor is a
parameter of two modules (a tied weight: an output projection that uses
the embedding's weight), or one submodule is registered under two parents,
`parameters()`, `named_parameters()`, `own_parameters()` and `MlLayer`'s
`parameters()` and `named_parameters()` give the tensor once, under the
first of its names in registration order; `buffers()` and
`named_buffers()` do the same for a buffer. This is what PyTorch's
`named_parameters()` and `named_buffers()` do, and it is a deliberate
difference from LibTorch's C++ frontend, whose `Module::parameters()`
lists such a tensor under each name: an optimizer made from that list
steps the tensor twice a step and updates its state twice, so a tied model
trains to other numbers than in PyTorch, without an error. In Iron a tied
model made from `parameters()` trains as in PyTorch, bit for bit on the
same kernels (`tests/integration/ml/frontend/tied.iron` against PyTorch
2.15.0 and against C++ that removes the duplicates itself).

Everything that goes by name still sees every name: `parameter(name)` and
`buffer(name)` find a tied tensor under each of its names, `save` writes
it under each (an archive LibTorch writes and reads), and `load` reads
each name back into the one tensor, which stays shared. A program that
needs LibTorch's list with every name builds it from those names.
`named_children()` and `named_modules()` are not changed: a submodule
registered under two parents is listed under each.

`to_dtype(dtype)` converts what PyTorch's `Module.to(dtype)` converts: the
floating point and complex parameters, their gradients, and the floating
point and complex buffers, of the module and of every submodule. An integer
or Bool buffer (the count of a batch normalization, an index, a mask) keeps
its type and its values. This is a deliberate difference from LibTorch's C++
`Module::to(dtype)`, which converts every tensor and leaves the gradients.
`dtype` is a floating point or complex type; another is an
`InvalidArgument` error and changes nothing. A converted parameter stays the
tensor an optimizer holds; what the optimizer itself has kept for it (a
momentum) is not converted, as in PyTorch. `to(device)` moves the gradients
with their parameters.

`load` and `load_from` compare the archive with the module before they
change anything, and then copy the archive's values into the module's own
parameters and buffers. The module keeps its tensors, so an optimizer made
before the load steps the loaded values, and it keeps its device and its
element types wherever the file was saved. The archive must hold exactly
what `save` writes for this module:

- every parameter, buffer and submodule of the module, under its name;
- no other tensor and no other nested archive: a file with one more
  layer is refused. A number, a Bool or a string beside the module's keys
  (an epoch count, the `training` flag of a scripted module) is not part
  of a module's state and is passed over;
- each tensor with the size and the element type of the module's. A
  `Double` file does not load into a `Float` module, nor the other way
  round: convert the module with `to_dtype` first.

A tensor of the module that cannot be written where it is (an expanded
one, or one made in an inference mode region and loaded outside it) is
refused too. Tensors of the module that share memory (one tensor
registered under two names, views of one tensor) load a file whose values
they can all hold, as the file the module itself saved, and are refused,
unchanged, when they cannot. Every tensor is read back after the load;
tensors over the same bytes that do not show it before they are written
(two maps of one file) are found only then, and the error says that the
module holds a part of the archive.

Anything else is an `InvalidArgument` error that names every key that
differs (the first twelve, and the count of the rest) by its dotted name,
with both sizes and element types, and the module is as it was before the
call:

```text
MlModule.load: the archive does not match the module: 'body.0.weight' is [6, 4] Float in the archive and [5, 4] Float in the module; 'head.bias' (parameter [3] Float) is missing from the archive; 'extra' is a submodule of the archive and not in the module
```

LibTorch's C++ `Module::load` checks none of this but the missing key: it
makes each parameter the tensor of the file, whatever its size, reads the
bytes of another element type as the module's, passes over keys the module
does not have, moves the module to the file's device, and leaves two
modules loaded from one archive sharing their tensors. To keep tensors
beside a model in one file, give the model its own nested archive
(`write_archive("model", a)` and `load(archive.read_archive("model"))`);
the same call loads one submodule from the file of a larger model. A
buffer and a parameter are not told apart when an archive is read. A
parameter that is a view of another tensor is written through the view.
<!-- /unreleased -->
<!-- released: `load` and `load_from` do what LibTorch's C++ modules do: each parameter
and buffer becomes the tensor of the file. The model does not check the
file against itself: a file saved from a layer of other sizes loads
without an error and the layer then has those sizes, and a file saved on
another device leaves the model on that device. To place a file's tensors,
load it with `module().load(MlInputArchive.load_from_to(path, device))`.
Whether `load` should instead copy into the model's own parameters and
refuse other sizes is open (#2497). -->

A model is an object that implements `MlLayer`: it holds an `MlModule`,
registers its layers as submodules, and calls their `forward` from its own.
`MlLayer` requires `module()` and `forward(x: Tensor) -> MlResult[Tensor]`;
`parameters`, `named_parameters`, `train`, `eval`, `is_training`, `to`,
`zero_grad`, `save_to` and `load_from` have defaults that act on
`module()`.

<!-- doctest-skip: building installs the ml backend (LibTorch) -->
```iron
object Net impl MlLayer {
    val core: MlModule
    val fc1: MlLinear
    val fc2: MlLinear

    readonly func module() -> MlModule {
        return self.core
    }

    readonly func forward(x: Tensor) -> MlResult[Tensor] {
        match self.fc1.forward(x) {
            MlResult.Ok(h) -> return self.fc2.forward(h)
            MlResult.Err(e) -> {
                val err: MlResult[Tensor] = MlResult.Err(e)
                return err
            }
        }
    }
}
```

`MlSequential` runs any `MlLayer`s in order, registered as `"0"`, `"1"`,
... as upstream's `Sequential` names them.

<!-- unreleased -->
Every public module of the pinned `torch::nn` is bound, each with
`new(required...)` and `new_with(MlXOptions)` whose `of(...)` /
`defaults()` are upstream's defaults, `forward` with upstream's arguments
and results, and `module()`.

Objects that implement `MlLayer` themselves: `MlLinear`, `MlConv1d/2d/3d`,
`MlBatchNorm1d/2d/3d`, `MlLayerNorm`, `MlGroupNorm`, `MlDropout`,
`MlDropout2d`, `MlEmbedding`, `MlReLU`, `MlLeakyReLU`, `MlGELU`, `MlTanh`,
`MlSigmoid`, `MlSoftmax`, `MlLogSoftmax`, `MlIdentity`, `MlFlatten`,
`MlMaxPool2d`, `MlAvgPool2d`, `MlSequential` and `MlFunctional`.

The other modules whose `forward` takes one tensor and returns one are
plain objects with a `layer()` method, which gives the module as an
`MlLayer` (an `MlBuiltinLayer` on the same upstream module: same
parameters, same mode). Use it where an `MlLayer` is wanted, such as
`MlSequential.push`:

| Family | Objects with `layer()` |
| --- | --- |
| Activations | `MlELU`, `MlCELU`, `MlSELU`, `MlSiLU`, `MlMish`, `MlGLU`, `MlPReLU`, `MlRReLU`, `MlReLU6`, `MlSoftplus`, `MlSoftsign`, `MlSoftmin`, `MlSoftmax2d`, `MlSoftshrink`, `MlHardshrink`, `MlHardtanh`, `MlTanhshrink`, `MlLogSigmoid`, `MlThreshold` |
| Convolution and shape | `MlConvTranspose1d/2d/3d`, `MlFold`, `MlUnfold`, `MlUpsample`, `MlPixelShuffle`, `MlPixelUnshuffle`, `MlUnflatten` |
| Pooling | `MlAvgPool1d/3d`, `MlMaxPool1d/3d`, `MlAdaptiveAvgPool1d/2d/3d`, `MlAdaptiveMaxPool1d/2d/3d`, `MlLPPool1d/2d/3d`, `MlFractionalMaxPool2d/3d` |
| Padding | `MlReflectionPad1d/2d/3d`, `MlReplicationPad1d/2d/3d`, `MlZeroPad1d/2d/3d`, `MlConstantPad1d/2d/3d` |
| Normalization and dropout | `MlInstanceNorm1d/2d/3d`, `MlLocalResponseNorm`, `MlCrossMapLRN2d`, `MlAlphaDropout`, `MlFeatureAlphaDropout`, `MlDropout3d` |
| Others | `MlTransformerEncoderLayer`, `MlTransformerEncoder`, `MlEmbeddingBag` |

They are not `MlLayer` implementors themselves because of what an
implementor costs: the compiler checks every implementor of an interface
a program uses, so each one adds about four million instructions to the
check of every program with a layer (#2138).

Modules with other arguments or results:
- **Attention:** `MlMultiheadAttention.forward(query, key, value)` returns
  an `MlAttentionOutput` (`output`, and `weights` unless `need_weights` is
  off). `forward_with` takes an `MlMultiheadAttentionForwardOptions`
  (`key_padding_mask`, `need_weights`, `attn_mask`,
  `average_attn_weights`). The function `scaled_dot_product_attention` is
  the operator `Ml.scaled_dot_product_attention`.
- **Transformers:** `MlTransformerEncoderLayer`, `MlTransformerDecoderLayer`,
  `MlTransformerEncoder`, `MlTransformerDecoder` and `MlTransformer`. The
  decoders and the transformer take `(tgt, memory)` and `(src, tgt)`;
  `forward_with` takes the masks in an `MlTransformerEncoderMasks`,
  `MlTransformerDecoderMasks` or `MlTransformerMasks`, each `null` by
  default. `MlTransformer.generate_square_subsequent_mask(n)` is
  upstream's: it makes the mask on the CPU, and a model on another device
  refuses it until it is moved there (`mask.to(device)`). The encoder and decoder take the options of their layer and
  an optional final `MlLayerNormOptions`. As in upstream's C++ frontend,
  the input is `(sequence, batch, feature)`: there is no `batch_first`,
  and the transformer has no custom encoder or decoder.
- **Recurrent:** `MlRNN` (as `MlLSTM` and `MlGRU`: `forward` returns the
  output and the final state, `forward_from` takes the initial one) and
  the cells `MlRNNCell`, `MlGRUCell` (`forward(x)`, `forward_from(x, h)`)
  and `MlLSTMCell` (an `MlLSTMCellOutput` of `h` and `c`).
- **Pooling with indices:** `forward_with_indices` on the max pools
  (`MlMaxPool1d/2d/3d`, `MlAdaptiveMaxPool1d/2d/3d`,
  `MlFractionalMaxPool2d/3d`) returns an `MlPoolOutput` (`output`,
  `indices`), and `MlMaxUnpool1d/2d/3d.forward(x, indices)` takes them.
  `MlMaxUnpool.forward_with(x, indices, output_size)` takes the whole
  size, batch and channels included, as upstream's C++ does.
- **Transposed convolution:** `forward_with(x, output_size)`.
- **Embedding bag:** `forward(input)` for a 2-D input,
  `forward_with(input, offsets, per_sample_weights)`.
- **Two inputs:** `MlBilinear`, `MlCosineSimilarity`, `MlPairwiseDistance`.
- **Losses:** `MlMSELoss`, `MlL1Loss`, `MlCrossEntropyLoss`, `MlNLLLoss`,
  `MlBCEWithLogitsLoss`, `MlBCELoss`, `MlHuberLoss`, `MlSmoothL1Loss`,
  `MlKLDivLoss`, `MlPoissonNLLLoss`, `MlHingeEmbeddingLoss`,
  `MlMultiMarginLoss`, `MlMultiLabelMarginLoss`,
  `MlMultiLabelSoftMarginLoss`, `MlSoftMarginLoss` (input and target);
  `MlCosineEmbeddingLoss`, `MlMarginRankingLoss` (two inputs and a
  target); `MlTripletMarginLoss` and `MlTripletMarginWithDistanceLoss`
  (anchor, positive, negative; the second has
  `forward_with(anchor, positive, negative, distance)` for a distance
  function of your own); `MlCTCLoss` (log probabilities, targets, input
  lengths, target lengths); `MlAdaptiveLogSoftmaxWithLoss`, whose
  `forward` returns an `MlAdaptiveSoftmaxOutput` (`output`, `loss`) and
  which has `log_prob` and `predict`.
- **Containers:** `MlModuleList` (`push`, `extend`, `get`, `len`; iterate
  its `layers` field from a `readonly` method), `MlModuleDict` (`insert`,
  `get`, `contains`, `keys`), `MlParameterList` (`append`, `get`) and
  `MlParameterDict` (`insert`, `get`, `keys`, `values`). Each registers
  what it is given under upstream's names, so the archive of a model that
  holds one is upstream's.
- **`MlFunctional.new(f)`** makes a function a layer. As upstream's, it
  has no parameters and is skipped by `save` and `load`.

```iron
import ml

// An encoder of two layers over (sequence, batch, 16) with a padding
// mask, and a head built from modules that are not MlLayer objects
// themselves.
func encode(x: Tensor, padding: Tensor) -> MlResult[Tensor] {
    val layer = MlTransformerEncoderLayerOptions.of(16, 4)
    match MlTransformerEncoder.new(layer, 2) {
        MlResult.Ok(encoder) -> return encoder.forward_with(x, MlTransformerEncoderMasks(null, padding))
        MlResult.Err(e) -> {
            val err: MlResult[Tensor] = MlResult.Err(e)
            return err
        }
    }
}

// The caller makes the MlSequential and keeps it: it owns the list of its
// layers, so a function fills one rather than returning it in a result.
func head(var seq: MlSequential) -> MlError? {
    match MlSiLU.new() {
        MlResult.Ok(act) -> {
            val failed = seq.push(act.layer())
            if failed != null {
                return failed
            }
        }
        MlResult.Err(e) -> return e
    }
    match MlLinear.new(16, 2) {
        MlResult.Ok(fc) -> return seq.push(fc)
        MlResult.Err(e) -> return e
    }
}
```
<!-- /unreleased -->
<!-- released:
Built-in layers, each with `new(required...)` and
`new_with(MlXOptions)` whose `of(...)` / `defaults()` are upstream's
defaults: `MlLinear`, `MlConv1d/2d/3d`, `MlBatchNorm1d/2d/3d`,
`MlLayerNorm`, `MlGroupNorm`, `MlDropout`, `MlDropout2d`, `MlEmbedding`,
`MlReLU`, `MlLeakyReLU`, `MlGELU`, `MlTanh`, `MlSigmoid`, `MlSoftmax`,
`MlLogSoftmax`, `MlIdentity`, `MlFlatten`, `MlMaxPool2d`, `MlAvgPool2d`
(`MlLayer`s); `MlLSTM` and `MlGRU`, whose `forward` returns the output and
final states (`forward_from` takes initial ones); and the losses
`MlMSELoss`, `MlL1Loss`, `MlCrossEntropyLoss`, `MlNLLLoss`,
`MlBCEWithLogitsLoss`, whose `forward` takes the input and the target.
The other upstream modules are listed as missing in the frontend
inventory; their functional forms are operators.
-->

The loss weights are optional fields of the options, `null` by default
as upstream. The module keeps them as buffers, so `to` moves them with it.
- `MlCrossEntropyLossOptions.weight` and `MlNLLLossOptions.weight`: one
  weight per class. With mean reduction, the loss is divided by the sum of
  the targets' weights.
- `MlBCEWithLogitsLossOptions.weight`: a weight on each element's loss,
  broadcast against the input.
- `MlBCEWithLogitsLossOptions.pos_weight`: a weight on the positive term
  of each class, broadcast along the last dimension. For a class with few
  positives, set it to negatives / positives.

```iron
import ml

// One label with nine negatives for each positive: pos_weight is [9.0].
func imbalanced_loss() -> MlResult[MlBCEWithLogitsLoss] {
    match Ml.from_floats([9.0], [1], MlDevice.cpu()) {
        MlResult.Ok(pos_weight) -> return MlBCEWithLogitsLoss.new_with(
            MlBCEWithLogitsLossOptions(MlReduction.Mean, null, pos_weight))
        MlResult.Err(e) -> {
            val err: MlResult[MlBCEWithLogitsLoss] = MlResult.Err(e)
            return err
        }
    }
}
```

<!-- unreleased -->
`MlBCELossOptions.weight`, `MlMultiMarginLossOptions.weight` and
`MlMultiLabelSoftMarginLossOptions.weight` are the same kind of field.
<!-- /unreleased -->
<!-- released:
Three other upstream losses take a weight, and none of them has a module here:
- `BCELoss` and `MultiMarginLoss`: their operators take it in their
  options (`Ml.binary_cross_entropy_with`, `Ml.multi_margin_loss_with`).
- `MultiLabelSoftMarginLoss`: it has no single operator.
-->

`MlInit` has upstream's `torch::nn::init` functions (`xavier_uniform`,
`kaiming_normal`, ..., `calculate_gain`), which fill a tensor in place
without recording it for autograd. `Ml.clip_grad_norm`,
`Ml.clip_grad_value`, `Ml.parameters_to_vector` and
`Ml.vector_to_parameters` are `torch::nn::utils`.

## Optimizers

`src/stdlib/ml_optim.iron` binds upstream's `torch::optim` classes, so a
step, the state it keeps and the checkpoint it writes are upstream's: an
optimizer saved by C++ with `torch::save(optimizer, path)` loads in Iron,
and the other way round.

| Iron | Upstream |
| --- | --- |
| `MlOptimizer.sgd(params, MlSGDOptions)` | `SGD` (`MlSGDOptions.of(lr)`) |
| `MlOptimizer.adam`, `MlOptimizer.adamw` with `MlAdamOptions` | `Adam`, `AdamW` (`defaults()`, `adamw_defaults()`) |
| `MlOptimizer.adagrad(params, MlAdagradOptions)` | `Adagrad` |
| `MlOptimizer.rmsprop(params, MlRMSpropOptions)` | `RMSprop` |
| `MlOptimizer.lbfgs(params, MlLBFGSOptions)` | `LBFGS` (`strong_wolfe` selects the line search) |
| `step()`, `step_with(closure)`, `zero_grad()` | `step(closure)`, `zero_grad(true)` |
| `add_param_group(params)`, `add_param_group_sgd(params, options)`, ... | `add_param_group` |
| `group_count()`, `lr(group)`, `set_lr(group, lr)`, `group_params(group)` | `param_groups()` |
| `save(archive)`, `load(archive)`, `save_to(path)`, `load_from(path)` | `save`, `load`, `torch::save` / `torch::load` |
| `MlScheduler.step_lr(opt, step_size, gamma)`, `step()` | `StepLR` |
| `MlScheduler.reduce_on_plateau(opt, MlPlateauOptions)`, `step_on(metric)` | `ReduceLROnPlateauScheduler` |

A parameter belongs to one group. `add_param_group` and its variants
return an `InvalidArgument` error for a tensor that is already in a group
of the optimizer, as PyTorch's `add_param_group` does; LibTorch's C++
optimizers would step it once for each group.
<!-- unreleased -->
An LBFGS has one group, the one it was made with: `add_param_group` returns
an `InvalidArgument` error for it, and it steps as before.
LibTorch's C++ `add_param_group` takes the group, and no step works after it.

A parameter added to an Adagrad starts with the state its constructor
would give it, filled with the group's own `initial_accumulator_value`
when the group has options; LibTorch's C++ `add_param_group` makes none,
and its Adagrad cannot step afterwards.

A tensor is in an optimizer once. Every constructor (`sgd`, `adam`,
`adamw`, `adagrad`, `rmsprop`, `lbfgs`) and every `add_param_group`
returns an `InvalidArgument` error for a list that holds one tensor twice,
where LibTorch's C++ optimizers take the list as it is and step the tensor
twice a step (PyTorch warns and steps it twice too). The `parameters()` of
a module list a tied tensor once (see [Modules](#modules)), so this
concerns a list a program builds itself:

```text
MlOptimizer.sgd: parameter 2 of the list is parameter 0 again: an optimizer holds a tensor once
```
<!-- /unreleased -->

<!-- unreleased -->
`load` and `load_from` compare the archive with the optimizer before they
change it. The archive must hold the state of an optimizer of the same
kind, with the same number of groups and of parameters in each, and every
tensor of the state (the momentum buffer of SGD, the moments of Adam and
AdamW, the sums of Adagrad and RMSprop, the vectors of LBFGS) must have
the size and the element type of its parameter. Anything else is an
`InvalidArgument` error and the optimizer keeps its state and options:

```text
MlOptimizer.load: the archive does not match the optimizer: exp_avg of parameter 0 of group 0 is [2, 5] Float in the archive, and the parameter is [3, 4] Float
MlOptimizer.load: the archive holds the state of an Adam optimizer, and this optimizer is an AdamW
```

LibTorch compares only the two counts, so the state of a model of other
sizes loaded and the next step failed or, where the sizes broadcast, went
on with it. After a load the optimizer is the saved one: a parameter the
file has no state for has none (LibTorch leaves it the state it had). A
loaded state is a copy on the device of its parameter, so two optimizers
loaded from one archive do not step each other's moments. `save` writes
the kind of the optimizer under the key `iron_ml_optimizer`, which
LibTorch's own `load` passes over. A file written by C++ has no such key:
its kind is known only as far as its keys tell, and those of Adam and
AdamW are the same. The format LibTorch wrote before version 1.5 (a file
without the key `pytorch_version`) is refused: LibTorch's reader of it
reads past the parameters when the file holds more buffers than the
optimizer has parameters. LBFGS keeps vectors as long as all its
parameters together, so its state is compared by length and element
type. A checkpoint keeps the LBFGS history between steps. The next step
computes its temporary coefficients again. The state of an optimizer
over a tied model saves and loads. Its parameters hold each tensor once.
<!-- /unreleased -->

`step_with` takes a loss closure, `func() -> MlResult[Tensor]`: it zeroes
the gradients, runs the model, calls `backward` and returns the loss.
LBFGS needs one (its `step()` is an `InvalidArgument` error) and calls it
several times; the other optimizers call it once. The bridge calls the
closure on the thread that called `step_with`, during the call, and never
after it returns, so the closure may capture anything a local function
could. An error the closure returns ends the step: the bridge stops it
and `step_with` returns that error. A panic in the closure stops the
program, as a panic anywhere does (section 7.5 of the language
definition); no C++ exception crosses the closure, since every ml call
it makes reports failures as values. The result is the loss of the first
evaluation.
<!-- unreleased -->
A NaN there is a loss that was NaN. A closure that returns an undefined
tensor (one an operator leaves out, see `Tensor.defined()`) gives an
`InvalidArgument` error, and nothing is stepped.
<!-- /unreleased -->

<!-- unreleased -->
### Mixed precision

`MlGradScaler` is PyTorch's `torch.amp.GradScaler`, which exists only in
Python. It multiplies the loss by a scale before `backward`, so that small
Float16 gradients do not round to zero, and divides the gradients by it
before the step. A step whose gradients hold an inf or a NaN is skipped and
the scale backs off; after `growth_interval` steps in a row without one the
scale grows. It runs PyTorch's algorithm on the same ATen kernels, so
every scale, skipped step and parameter is the one PyTorch gives
(`tests/integration/ml/amp_pytorch.py` records them).

| Iron | Upstream |
| --- | --- |
| `MlGradScaler.new(device)`, `new_with(device, MlGradScalerOptions)` | `GradScaler(device, init_scale, growth_factor, backoff_factor, growth_interval, enabled)` |
| `scale(loss) -> MlResult[Tensor]` | `scale(outputs)` |
| `unscale(optimizer) -> MlError?` | `unscale_(optimizer)` |
| `step(optimizer) -> MlResult[Bool]` | `step(optimizer)` (true: the optimizer stepped) |
| `update()`, `update_to(new_scale)` | `update()`, `update(new_scale)` |
| `get_scale()`, `get_growth_tracker()` | `get_scale()`, `_get_growth_tracker()` |
| `get_growth_factor()`, `set_growth_factor(f)`, and the same for the backoff factor and the growth interval | the same names |
| `is_enabled()` | `is_enabled()` |
| `save(archive)`, `load(archive)`, `save_to(path)`, `load_from(path)` | `state_dict()`, `load_state_dict(d)` |

`MlGradScalerOptions.defaults()` holds PyTorch's: an initial scale of
65536, a growth factor of 2, a backoff factor of 0.5, a growth interval of
2000, enabled. The scale is made on the device of the first loss it scales.
A disabled scaler passes everything through: `scale` returns the loss
itself, `step` steps, `get_scale()` is 1. So one loop serves Float16, which
needs the scaler, and BFloat16, which has Float32's range and needs none:

```iron
import ml
import os

func ok[T](r: MlResult[T]) -> T {
    match r {
        MlResult.Ok(v) -> return v
        MlResult.Err(e) -> {
            println(e.to_string())
            OS.exit(1)
        }
    }
    return ok(r)
}

func check(e: MlError?) {
    if e != null {
        println(e.to_string())
        OS.exit(1)
    }
}

// The loss in an autocast region; the region ends with the function.
func forward(net: MlSequential, x: Tensor, y: Tensor, device: MlDevice, dtype: MlDtype) -> Tensor {
    match MlAutocastGuard.new(device, dtype) {
        MlResult.Ok(region) -> return ok(Ml.mse_loss(ok(net.forward(x)), y))
        MlResult.Err(e) -> {
            println(e.to_string())
            OS.exit(1)
        }
    }
    return forward(net, x, y, device, dtype)
}

func main() {
    // Float16 and a scaler on a GPU, BFloat16 without one on the CPU.
    var device = MlDevice.cpu()
    var dtype = MlDtype.BFloat16
    if Ml.cuda_is_available() {
        device = MlDevice.cuda(0)
        dtype = MlDtype.Float16
    }
    Ml.manual_seed(0)
    var net = MlSequential.new()
    check(net.push(ok(MlLinear.new(4, 8))))
    check(net.push(ok(MlReLU.new())))
    check(net.push(ok(MlLinear.new(8, 1))))
    check(net.to(device))
    val x = ok(ok(Ml.randn([32, 4])).to(device))
    val y = ok(ok(Ml.randn([32, 1])).to(device))
    val opt = ok(MlOptimizer.adam(net.parameters(), MlAdamOptions.defaults()))
    var options = MlGradScalerOptions.defaults()
    options.enabled = dtype == MlDtype.Float16
    val scaler = ok(MlGradScaler.new_with(device, options))
    var skipped = 0
    for i in range(20) {
        check(opt.zero_grad())
        val loss = forward(net, x, y, device, dtype)
        check(ok(scaler.scale(loss)).backward())
        // Unscaled gradients, to clip them; step would unscale otherwise.
        check(scaler.unscale(opt))
        val _ = ok(Ml.clip_grad_norm(net.parameters(), 1.0, 2.0))
        if not ok(scaler.step(opt)) {
            skipped += 1
        }
        check(scaler.update())
    }
    println("{dtype}: {skipped} steps skipped, scale {ok(scaler.get_scale())}")
}
```

The scaler follows PyTorch's rules and returns its errors:
- `unscale` a second time before `update`, or after `step`, and `step` a
  second time before `update`, are `Torch` errors;
- `unscale`, `step` or `update` before any `scale`, `step` for an
  optimizer none of whose parameters has a gradient, and `update` with no
  step since the last one, are `InvalidArgument` errors;
- Float16 gradients (of Float16 parameters) are a `Value` error: keep the
  parameters in Float32 and let autocast lower the precision;
- an enabled scaler with a growth factor of 1 or less, or a backoff factor
  of 1 or more, is an `InvalidArgument` error, and an enabled scaler on
  `cuda` without a CUDA device a `DeviceUnavailable` error (PyTorch warns
  and disables it);
- `step` of LBFGS is an `InvalidArgument` error: it needs a loss closure,
  which PyTorch's scaler does not support either.

`save` writes PyTorch's state_dict keys (`scale`, `growth_factor`,
`backoff_factor`, `growth_interval`, `_growth_tracker`), and a disabled
scaler writes none. `load` into an enabled scaler of an archive without
them is a `Torch` error and changes nothing; a disabled scaler loads
nothing. Copies of an `MlGradScaler` share it. A scaler keeps each
optimizer it has unscaled or stepped alive until the next `update`.
<!-- /unreleased -->

## Data

`src/stdlib/ml_data.iron` follows upstream's `torch::data`. The samplers
are upstream's own classes, so they draw the same indices as a C++ program
and save their position in the same archive format. The data loader is
Iron code, and its workers are Iron tasks.

| Iron | Upstream |
| --- | --- |
| `MlExample(data, target)`, `MlExample.stack(batch)` | `Example<>`, `transforms::Stack<>` |
| `interface MlDataset`: `get(index)`, `size()`, `get_batch(indices)` | `datasets::Dataset` |
| `MlTensorDataset(data, target)` | `datasets::TensorDataset`, with a target |
| `MlMnist.load(root, train)` | `datasets::MNIST` |
| `MlMapDataset.new(dataset, transform)` | `Dataset::map` |
| `MlTransforms.normalize(mean, stddev)` | `transforms::Normalize<>` |
| `MlSampler.sequential(size)`, `random(size)` | `SequentialSampler`, `RandomSampler` |
| `MlSampler.distributed_random(size, replicas, rank, allow_duplicates)`, `distributed_sequential(...)`, `set_epoch(epoch)` | `DistributedRandomSampler`, `DistributedSequentialSampler` |
| `reset(size)`, `next(batch_size)`, `save`, `load`, `save_to`, `load_from` | `Sampler::reset`, `next`, `save`, `load` |
| `MlDataLoaderOptions(batch_size, workers, max_jobs, enforce_ordering, drop_last)`, `of(batch_size)` | `DataLoaderOptions` |
| `MlDataLoader.new(dataset, sampler, options)`, `next()`, `reset()` | `make_data_loader`, iteration, `begin()` |

The examples a dataset returns are `MlExample`, a data tensor and a target
tensor. Upstream's `TensorDataset` has no target; `MlTensorDataset` takes
one, and there is no form without a target. An Iron dataset implements
`MlDataset`. Its `get_batch` defaults to calling `get` for each index, as
upstream's does. `MlMnist.load` reads the idx files of the train or test
set with upstream's reader; `MlMnist` is a dataset of its images and
targets.

A loader returns the batches of an epoch from `next()`, which is
`MlResult[[MlExample]]?`, then null. The first `next()` after `new`, after
that null or after `reset()` starts an epoch, as upstream's `begin()` does
at the start of each loop: it resets the sampler to the dataset's size and
requests the first batches. A batch is a list of examples, and
`MlExample.stack` collates it. An error from the dataset becomes the
result of the batch it belongs to, and later batches still come:

```iron
import ml

func train_epoch(dataset: MlDataset, sampler: MlSampler, train_on: func([MlExample]) -> Void) {
    var loader = MlDataLoader.new(dataset, sampler, MlDataLoaderOptions(32, 2, null, true, false))
    while true {
        val b = loader.next()
        if b == null {
            break
        }
        match b {
            MlResult.Ok(examples) -> train_on(examples)
            MlResult.Err(e) -> println(e.to_string())
        }
    }
}
```

**Workers.** With `workers` 0, `next()` calls the dataset on the calling
thread. With `workers` > 0 the loader starts that many tasks, and they call
`get_batch`, and so `get`, while `next()` waits. Several run at once. Up to
`max_jobs` batches are requested ahead (`2 * workers` when null). With
`enforce_ordering` the batches arrive in the sampler's order; without it
they arrive as they are ready.

Because of this, `MlDataset` is a `threadsafe interface` (section 5.3.1 of
the language definition): an object that implements it must hold only
thread-safe values, such as scalars, strings, tensors, lists of these,
other datasets, and `threadsafe` functions. Its `get` is `readonly`, so it
changes nothing in the dataset. A `MlMapDataset` transform is
`threadsafe func(MlExample) -> MlResult[MlExample]`. A dataset that shares
an object it could write is rejected where it declares `impl MlDataset`:

```text
error[E0840]: `Counting` implements `threadsafe interface MlDataset`, but its field `tally` is a `shared Tally`, which has the `var` field `count`
```

Options the loader refuses are the error of the first batch of every
epoch, and no worker is started: a batch size below 1, a negative number
of workers, and with workers a `max_jobs` below 1. Without workers
`max_jobs` is not used.

State a dataset must change goes behind a lock: a `shared Mutex[T]` field
of a thread-safe `T` is allowed.

Dropping a loader stops its workers and waits for them. Batches that were
requested and not yet returned are discarded. A worker is never stuck in
a send when this happens, because the result queue holds `max_jobs`
batches. `reset()` in the middle of an epoch waits for the batches the
workers are still making and discards them. A panic in the dataset stops
the program, as any panic does (section 7.5).

The sampler is used only by the thread that calls `next()`. Upstream's
`timeout` option is not offered: Iron's `Channel` has no timed receive
(#1401). Upstream's chunk, stateful, stream and shared-batch datasets are
not bound yet. The inventory lists all of these as missing.

<!-- unreleased -->
### Coverage on CUDA

`test_ml_parity_gpu` runs every parity case on `cuda:0` and compares it
with native C++ on the same device, bit for bit. A case of a factory that
names no device makes its tensor on the CPU whatever the test device is,
so each such case has a twin (`NAME_dev`) that gives the factory the test
device: 76 twins, 2291 cases in all. The `cuda` column of the inventory
says, for each of the 2192 verified overloads, what its cases did on
`cuda:0` in the last run of `scripts/ml/gpu_run.sh` (LibTorch 2.15.0+cu132
on an RTX 4080; `python3 src/ml/gen/ml_ops.py stats` prints the totals):

| `cuda` | Overloads | Meaning |
| --- | --- | --- |
| `verified` | 1448 | every case agrees with native C++ on `cuda:0`, and at least one gives a result that is on the device |
| `partial:cpu-generator` | 3 | as `verified`, and one more case raises on `cuda:0` only: it gives a generator of the device to a factory that names no device (`randint`, `randn` and `randperm` with a generator; LibTorch refuses it and the twin on the device passes) |
| `gap:no-cuda-kernel` | 8 | LibTorch has no CUDA kernel: `from_file`, `histogram` with a bin count, `histogramdd`, `narrow_copy` with `out`, `mkldnn_rnn_layer_backward` |
| `host` | 36 | the cases agree and the result is not a tensor on the device: a number, a Bool or an element type (`equal`, `item`, `is_floating_point`, `result_type`, `size`) |
| `error` | 697 | every case of the overload raises, the same error as native C++, on `cuda:0` and on the CPU: only an error path is compared, on either device |

So values computed on `cuda:0` are compared with native LibTorch for 1451
overloads, and for 36 more the result is a host value. The 697 `error`
rows are `verified` in the table above in the same sense on the CPU (709
overloads there have no case that gives a value): their generated cases
call the operator with arguments it refuses, and what is compared is the
error. No operator has a CPU case without a run on `cuda:0`. Sparse and
quantized overloads are among the `error` rows: their cases do not build
a sparse or quantized input.

A case that gives a value on the CPU and raises on `cuda:0` must be a line
of `tests/integration/ml/gpu/cuda_gaps.txt` with its cause, and the record
the column is derived from (`tests/integration/ml/gpu/cuda_cases.tsv`) is
compared with what the run gives, so the column cannot say more than what
ran.
<!-- /unreleased -->

## Frontend coverage

`src/ml/frontend_inventory.tsv` lists the C++ frontend beside the operators:
- every public `torch::nn` module of the pinned LibTorch, and the init and utils functions;
- archives, data loading, autograd, optimizers and schedulers;
- devices, runtime switches, <!-- unreleased -->TorchScript, <!-- /unreleased -->and the surfaces Iron does not bind (<!-- unreleased -->AOT Inductor<!-- /unreleased --><!-- released: TorchScript, AOT Inductor -->, distributed, custom operator registration).

Each row gives the upstream name, the Iron name, a status and, for a verified row, the test and programs that show it. `test_ml_frontend_inventory` checks that:
- every Iron name is declared;
- every verified row's programs use the names it lists.

With a backend package, `test_ml_frontend_inventory_pin` also checks that the module and optimizer rows match the installed headers.

| Surface | verified | implemented | missing | other |
| --- | --- | --- | --- | --- |
| `nn.module` (133 modules) | <!-- unreleased -->133<!-- /unreleased --><!-- released: 32 --> | | <!-- released: 101 --> | |
| `nn.init`, `nn.utils` | 18 | | | |
| `serialize` | <!-- unreleased -->8<!-- /unreleased --><!-- released: 6 --> | | | |
| `data` | 15 |  | 9 | |
| `autograd` | <!-- unreleased -->16<!-- /unreleased --><!-- released: 12 --> |  | <!-- unreleased -->1<!-- /unreleased --><!-- released: 4 --> | |
| `optim` | 12 |  | | |
| `device` | 6 | | 1 | 2 unavailable (MPS, XPU) |
| `runtime` | <!-- unreleased -->18<!-- /unreleased --><!-- released: 16 --> | | <!-- released: 1 --> | |
| `other` |<!-- unreleased --> 5<!-- /unreleased --> | | 5 | 2 operators, 2 outside |

<!-- unreleased -->Every module row is verified by a program of `tests/integration/ml/frontend` and its C++ twin: output, input and parameter gradients, buffers, training and evaluation mode, save and load in both directions, compared as bits. A row's note says what the C++ frontend itself lacks beside Python (`batch_first` of the transformer modules, for example).<!-- /unreleased --><!-- released: For most missing modules, the functional form is a generated operator (`avg_pool1d`, `elu`, `huber_loss`), and an `MlLayer` object whose `forward` calls it stands in for the module. The composite ones have no single operator; their rows say what they are built from. These include the transformer modules, `MultiheadAttention` and `AdaptiveLogSoftmaxWithLoss`. -->

<!-- unreleased -->
### Frontend coverage on CUDA

The `cuda` column of the frontend inventory says where each verified row
runs on a CUDA device:

| `cuda` | Rows | Meaning |
| --- | --- | --- |
| `test_ml_frontend_gpu` | 192 | the row's program in `tests/integration/ml/frontend` and its C++ twin run on `cuda:0` and print the same lines: every module, loss, initialization and parameter utility, the optimizers and their checkpoints, autograd, hooks on tensors and on autograd nodes, custom functions, archives, files `torch.save` wrote, the gradient scaler, a TorchScript module PyTorch saved, and the twelve element types |
| `test_ml_gpu` | 23 | a program of the GPU pass checks it on `cuda:0` against its own expected output, not against native C++: device calls, memory counters, determinism and cuDNN switches, the CUDA generator, checkpoints across devices, TorchScript methods and values against what PyTorch printed |
| `host` | 20 | not a device surface: datasets, samplers, loaders and their workers, thread counts, the CPU generator, the archive fixture |

Both sides of a frontend program draw initial parameters and inputs on the
CPU from the same seed and move them, so they start from the same bits on
the device; what is drawn afterwards (dropout, an initialization of a
device tensor) comes from the device's generator, seeded the same way.
Every tensor line of a GPU run carries `device=cuda:0`, and a run in which
no line does fails. The comparison is of bits: `frontend/cuda_bounds.txt`,
the list of lines that would be compared within a bound because LibTorch
has no deterministic CUDA kernel for them, holds one entry: the input
gradients of linear, bilinear, bicubic and trilinear upsampling in
`frontend/conv_more`, compared within 1e-6 of the value (one Float32 ulp,
1.2e-7, is what differs: the kernels add into the gradient in an order
that varies, and upstream lists them as non-deterministic on CUDA).
`frontend/conv_more` runs with cuDNN held to its deterministic algorithms
on both sides: without that a transposed convolution in three dimensions
through cuDNN does not repeat between two processes.

`frontend/dtypes` takes Float32, Float64, Float16, BFloat16, Int8, Int16,
Int32, Int64, UInt8, Bool, Complex64 and Complex128 through factories on
the device, a move from the host with conversion, arithmetic, reductions,
a matrix product, a gradient, `to` the CPU and back, a conversion to
Float64 and back, and `to_floats`, `to_ints`, `to_bools`, `to_float32s`
and `item` read from the device. Two sides that both raise would agree, so
the Iron side also runs on the CPU and every step that is a value there
and an error on `cuda:0` must be listed in `frontend/cuda_errors.txt`: 5
steps today, the matrix product of each integer type, for which LibTorch
has no CUDA kernel. (`prod` of every element type and `abs` and `neg` of
the complex ones, 16 steps, were listed until the package installed
NVRTC's builtins, #2835.)

cuDNN is off in these runs, as it is in the `cu132` package (see "cuDNN"
below): convolutions, recurrent layers and attention run LibTorch's own
CUDA kernels on both sides.
<!-- /unreleased -->

### Reproducibility

Rows tagged `repro` are what a program needs for training and inference it can repeat. <!-- unreleased -->All of them are bound.<!-- /unreleased --><!-- released: All of them are bound, except a gradient scaler for Float16 training. -->

Call this first in `main`, before any tensor work:

```iron
import ml

func main() {
    val e = Ml.enable_full_determinism(1449)
    if e != null {
        println(e.to_string())
    }
}
```

`Ml.enable_full_determinism(seed)` does the following:
- seeds every generator (`Ml.manual_seed`);
- sets `CUBLAS_WORKSPACE_CONFIG` to `:4096:8` unless it is set already;
- turns on deterministic algorithms;
- makes cuDNN deterministic with benchmark mode off;
- turns TF32 off for cuBLAS and cuDNN.

It applies all it can. If something cannot be applied, it returns an error naming that part. The usual case is the cuBLAS variable after CUDA work has started.

The switches one by one, named after PyTorch's:

| Iron | Upstream | Default |
| --- | --- | --- |
| `Ml.use_deterministic_algorithms(on, warn_only)`, `Ml.are_deterministic_algorithms_enabled()`, `Ml.is_deterministic_algorithms_warn_only_enabled()` | `torch.use_deterministic_algorithms` | off |
| `Ml.set_cudnn_deterministic`, `Ml.cudnn_deterministic` | `torch.backends.cudnn.deterministic` | off |
| `Ml.set_cudnn_benchmark`, `Ml.cudnn_benchmark` | `torch.backends.cudnn.benchmark` | off |
| `Ml.set_cuda_matmul_allow_tf32`, `Ml.cuda_matmul_allow_tf32` | `torch.backends.cuda.matmul.allow_tf32` | off |
| `Ml.set_cudnn_allow_tf32`, `Ml.cudnn_allow_tf32` | `torch.backends.cudnn.allow_tf32` | on |
| `Ml.set_float32_matmul_precision(MlMatmulPrecision)`, `Ml.float32_matmul_precision()` | `torch.set_float32_matmul_precision` | `Highest` |
| `Ml.set_num_threads`, `Ml.num_threads` | `torch.set_num_threads` | one per core |
| `Ml.set_num_interop_threads`, `Ml.num_interop_threads` | `torch.set_num_interop_threads` | one per core |
| `Ml.set_cublas_workspace_config(":4096:8")`, `Ml.cublas_workspace_config()` | the `CUBLAS_WORKSPACE_CONFIG` variable | unset |
| `MlAutocastGuard.new(device, dtype)`, <!-- unreleased -->`MlAutocastGuard.new_with(device, MlAutocastOptions)`, <!-- /unreleased -->`Ml.is_autocast_enabled(device)`<!-- unreleased -->, `Ml.get_autocast_dtype(device)`, `Ml.is_autocast_cache_enabled()`<!-- /unreleased --> | `torch.autocast`<!-- unreleased -->, `torch.get_autocast_dtype`, `torch.is_autocast_cache_enabled`<!-- /unreleased --> | off<!-- unreleased -->; BFloat16 on the CPU, Float16 on CUDA<!-- /unreleased --> |
| `Ml.cudnn_is_available()` | `torch.backends.cudnn.is_available` | |
| <!-- unreleased -->`Ml.cudnn_version()` | `torch.backends.cudnn.version` | `92600` with the `cu132` package, `null` where cuDNN is off<!-- /unreleased --> |

#### Ordering errors

Some switches only take effect before certain work has run. Setting them too late is an error, not a silent no-op:
- cuBLAS reads `CUBLAS_WORKSPACE_CONFIG` once, at its first use. After the first CUDA operation (`Ml.cuda_work_started()`), setting another value is an error, and so is `Ml.enable_full_determinism` when the variable is unset or different. The same value is accepted.
- LibTorch fixes the inter-op thread count at the first inter-op work or the second call. `set_num_interop_threads` after either is an error.

LibTorch 2.15 no longer checks the variable itself, so a run that never sets it is not stopped.

#### Autocast and other guards

`MlAutocastGuard` runs a region in Float16 or BFloat16 (upstream `torch.autocast`). Regions nest, and the guard's drop restores the outer region. <!-- unreleased -->`MlAutocastGuard.new_with(device, options)` takes the rest of `torch.autocast`'s arguments in `MlAutocastOptions` (`defaults()`: `dtype` null, `enabled` true, `cache_enabled` null). A null dtype is the thread's autocast dtype for the device (`Ml.get_autocast_dtype`), so a region inside another keeps the outer one's; `enabled = false` turns autocast off inside an enabled region, as `torch.autocast(enabled=False)` does; a null `cache_enabled` keeps the thread's setting. A region on `cuda` without a CUDA device is a `DeviceUnavailable` error where PyTorch warns and disables it; a disabled one is made anywhere. The dtype must be Float16 or BFloat16 even for a disabled region. Float16 training needs `MlGradScaler` (see "Mixed precision" under Optimizers).<!-- /unreleased --><!-- released: There is no gradient scaler. -->

The guards (`MlNoGradGuard`, `MlGradModeGuard`, `MlInferenceModeGuard`, `MlAnomalyGuard`, `MlAutocastGuard`) set a mode for the thread that made them. A guard dropped on another thread restores nothing, and the thread that made it keeps the mode. The compiler does not prevent sending a guard to another thread: the guard holds no state the thread rule can see, only a handle.

#### cuDNN

<!-- unreleased -->
The `cu132` package runs cuDNN 9.26.0.51, the build PyTorch 2.15.0+cu132 requires. LibTorch's CUDA archive holds only cuDNN's front library (`libcudnn.so.9`); the install adds the rest from NVIDIA's wheel (see [Installing a backend](#installing-a-backend)). With it, `Ml.cudnn_is_available()` is true and `Ml.cudnn_version()` is `92600`, and convolutions, batch norm, RNNs (`MlLSTM`, `MlGRU`, `MlRNN` and the operators under them), grid sampling, affine grids and CTC loss on a GPU run cuDNN's kernels, as in LibTorch and PyTorch. Measured on an RTX 4080 shared with other work, forward and backward, three runs each: a 3x3 convolution of a 32x64x56x56 batch takes 1.3 ms with cuDNN and 3.0 to 3.8 ms without; a two-layer LSTM (hidden size 256, 100 steps, batch 64) takes 7.1 to 7.3 ms with cuDNN and 31 to 69 ms without.
<!-- /unreleased -->
<!-- released:
The `cu132` package ships `libcudnn.so.9` without the cuDNN engine libraries. These come with the `nvidia-cudnn` wheel in PyTorch. The bridge finds them missing and turns cuDNN off, so cuDNN never runs. LibTorch uses its own CUDA kernels instead, for convolutions, batch norm, RNNs, grid sampling and CTC loss. Scaled dot-product attention picks among flash, memory-efficient and math attention without cuDNN.
-->

<!-- unreleased -->
**TF32.** cuDNN computes Float32 convolutions and RNNs in TF32 by default, which keeps 10 bits of the mantissa: LibTorch's default (`torch.backends.cudnn.allow_tf32`), and so Iron's, since defaults are LibTorch's. cuBLAS matrix products stay in full Float32 by default (`Ml.cuda_matmul_allow_tf32()` is false). What TF32 costs, as the largest difference from the CPU over the largest value (`gpu/cudnn.iron`, RTX 4080):
<!-- /unreleased -->
<!-- released:
The consequences:
- `Ml.cudnn_is_available()` is false.
- The cuDNN switches only round-trip.
- Performance: convolutions and RNNs run slower than with cuDNN.
-->

<!-- unreleased -->
| | TF32 on (default) | TF32 off |
| --- | --- | --- |
| `MlLSTM` output, final cell state, weight gradient (2 layers, bidirectional) | 2.7e-4 to 4.4e-4 | 2.4e-6 to 8.6e-6 |
| `MlGRU` output and weight gradient | 2.5e-4 to 3.6e-4 | 1.5e-6 to 5.5e-6 |
| `MlRNN` output | 5.4e-4 | 9.1e-6 |
| convolution weight gradient | 2.3e-5 to 3.7e-5 | 2.1e-7 to 4.3e-7 |
| convolution forward and input gradient, batch norm, attention, grid sampling | 4e-8 to 5e-7 | the same |

`Ml.set_cudnn_allow_tf32(false)` turns it off, and `Ml.enable_full_determinism` turns it off with the rest. A model whose results are compared with the CPU or across machines, or whose RNN states feed decisions where a relative error of a few 1e-4 matters (a trading model, for example), should turn it off. TF32 exists for speed, but in the measurement above turning it off cost nothing measurable (the convolution took 1.0 to 1.1 ms, the LSTM 4.3 to 9.6 ms); larger models or other GPUs may differ. Without cuDNN (below), LibTorch's own kernels do not use TF32 and agree with the CPU within 6e-7.

**Repeatability.** With `Ml.set_cudnn_deterministic(true)` and benchmark mode off, a convolution and its gradients, an `MlLSTM` forward and backward and batch norm give the same bits twice. `repro.iron` (an embedding, a convolution, batch norm and an LSTM, trained under `Ml.enable_full_determinism`) repeats its 20 training steps and a restart bit for bit on `cuda:0` with cuDNN on. Benchmark mode (`Ml.set_cudnn_benchmark(true)`) lets cuDNN time its algorithms and keep the fastest, which may differ between runs: leave it off where bits must repeat.

**cuDNN's own operators** (`Ml.cudnn_convolution`, `cudnn_convolution_transpose`, `cudnn_convolution_relu`, `cudnn_convolution_add_relu`, `cudnn_batch_norm` and its backward, `cudnn_affine_grid_generator` and `cudnn_grid_sampler` with their backwards and out forms) call cuDNN directly; each is compared bit for bit with native C++ on `cuda:0` by the parity test. `cudnn_convolution_relu` and `cudnn_convolution_add_relu` reach cuDNN only with operands LibTorch's kernels handle: one element type (Float32, Float16 or BFloat16), an input with a batch dimension, and a summand `z` that broadcasts to the output. Any other call is computed as `relu(conv(x) + alpha * z)` with LibTorch's plain operators, or refused as they refuse it. LibTorch itself keeps a compiled plan without noting the shape of `z` or the stride of the bias, and with a `z` that has to be broadcast it gives wrong numbers after a call with one of the output's size; so did Iron before bridge ABI 33, also in a module after `optimize_for_inference()`. `Ml.cudnn_is_acceptable(t)` says whether LibTorch would give `t` to cuDNN: true for a Float32, Float64 or Float16 tensor on a GPU with cuDNN on.

**Without cuDNN.** A package whose cuDNN libraries are missing (installed by an older compiler, or with files removed) has cuDNN off: the bridge checks for every library cuDNN loads beside `libcudnn.so.9` when it starts, and `iron ml status` says whether the selected package holds cuDNN. Then:
- `Ml.cudnn_is_available()` is false, `Ml.cudnn_version()` is null and `Ml.cudnn_is_acceptable` is false;
- the operators that would pick cuDNN run LibTorch's own CUDA kernels, slower; scaled dot-product attention picks among flash, memory-efficient and math attention;
- cuDNN's own operators return a `DeviceUnavailable` error that says cuDNN is not installed and to reinstall the package with `iron ml install --force`. (Before bridge ABI 24 they ended the process.)
- a TorchScript module follows the same rules. A traced module records cuDNN's switch as on in each of its convolutions; they run LibTorch's own kernel all the same. So do the convolutions that `optimize_for_inference()` joins with a ReLU, which LibTorch gives to cuDNN. A graph that calls one of cuDNN's own operators, or an operator of quantized tensors on the GPU, which LibTorch has only from cuDNN, gets the `DeviceUnavailable` error. (Before bridge ABI 32 each of these ended the process.)

`gpu/cudnn_absent.iron` and, for TorchScript, `gpu/jit_cudnn.iron` check all of it against a copy of the package without cuDNN's libraries and against one with a single library missing (cuDNN left on there fails in the backward pass of a convolution), and `gpu/determinism.iron`, `gpu/switches_gpu.iron` and `gpu/gpu_train.iron` run in both states.
<!-- /unreleased -->
<!-- released:
`gpu/determinism.iron` calls every entry point that picks cuDNN by its own switch, on `cuda:0`.
-->

<!-- unreleased -->
#### Operators compiled on the device

LibTorch has no kernel compiled ahead for some operators on CUDA: it
compiles one on the device, through NVRTC, the first time the operator
runs for an element type. Among them are `prod`, `det`, `logdet`,
`slogdet`, `linalg_det`, `linalg_slogdet`, `lgamma`, `mvlgamma`,
`digamma`, `polygamma`, `erfc`, `erfinv`, `exp2`, `sinc`, `i0`,
`kaiser_window`, the `special_` functions (the Bessel functions, the
orthogonal polynomials, `gammaln`, `psi`, `zeta`, `entr`, `erfcx`,
`ndtri`, `log_ndtr`, `i0e`, `i1`, `i1e` and the rest), `abs` and `neg` of
a complex tensor, and the gradients that use them (the gradient of
`lgamma` is `digamma`): 181 parity cases and 16 steps of
`frontend/dtypes` in all. The `cu132` package installs
the library NVRTC loads to compile, `libnvrtc-builtins.so.13.2`, beside
LibTorch's `libnvrtc.so.13`, so they work on a CUDA tensor as on the CPU:
`gpu/nvrtc.iron` holds 54 calls of them to 5e-6 of the CPU's result in Float32
(1.9e-7 at most was measured on an RTX 4080) and to 1e-12 in Float64.

The first call compiles, which takes about a second per kernel, and
LibTorch keeps the compiled kernel in `~/.cache/torch/kernels`
(`PYTORCH_KERNEL_CACHE_PATH` names another directory), where later
processes find it.

`iron ml status` says whether these operators are available in the
selected package. In a package without the library (LibTorch's archive
alone, or a package installed by an older compiler, which the compiler
reinstalls) each of them returns an `Err` of kind `Torch` on a CUDA tensor
that quotes NVRTC (`failed to open libnvrtc-builtins.so.13.2`) and says to
reinstall the package with `iron ml install --force`; the other operators
run. (A bridge built before this change gives the whole source of the
kernel, 12 to 34 kB, before NVRTC's lines.) Because of the kernel cache such a
package can seem to work on a machine where the library was once present,
for the kernels compiled then.

A program built with AddressSanitizer or ThreadSanitizer needs the
package's `libtorch/lib` on `LD_LIBRARY_PATH` for these operators: a
sanitizer's `dlopen` searches from the program rather than from
`libnvrtc.so.13`, which looks for its builtins beside itself, and without
it they return the same error, which says so.
<!-- /unreleased -->

#### AddressSanitizer

A program that uses CUDA and is built with AddressSanitizer must run with `ASAN_OPTIONS=protect_shadow_gap=0`. Without it, the CUDA driver fails to start: `cudaGetDeviceCount` reports an out-of-memory error, because AddressSanitizer has reserved the address range the driver maps. `run_parity.sh --asan` sets it.

#### What is repeatable

These hold with `Ml.enable_full_determinism`, shown by `repro.iron`. That test trains a model with an embedding, a convolution, batch norm, an LSTM, attention, dropout and a linear layer, with a loader of 2 workers, for 20 Adam steps:

<!-- unreleased -->
- **Two runs:** byte-identical on the CPU and on `cuda:0`.
- **Restart:** resuming from the step-10 checkpoint in a new process repeats steps 11 to 20 bit for bit.
- **Inference:** a loaded model in a new process, in eval mode under no-grad, gives the same bits.
- **CPU thread count:** training bits depend on the intra-op thread count. The same count gives the same bits; 1, 2, 4 and 8 threads give four different results. Inference of this model does not depend on it: 1 to 24 threads give the same bits.
- **CPU kernels:** the instruction set changes the bits. `ATEN_CPU_CAPABILITY` (ATen's kernels), `MKL_CBWR` (MKL's code path) and `ONEDNN_MAX_CPU_ISA` each do. With all three pinned to AVX2 the bits still depend on the processor: every Intel model the test has run on (Core i7-13700K, Xeon Platinum 8370C and 8573C, Xeon 6975P-C) gives one set of bits and every AMD model (EPYC 7763, 9V45, 9V74) gives another (#1556). This is an observation on those seven models, not a guarantee for a vendor: which library takes the other path is not known. `repro_cpu.out` (Intel) and `repro_cpu_amd.out` (AMD) hold the bits of the 20 steps and the inference on one thread under those pins. Each is expected to change only when LibTorch or the bridge's numeric behaviour changes, and such a change goes in the release notes. Do not expect a model trained on one processor to be reproduced bit for bit on another.
- **GPU bits:** these depend on the GPU, the driver and the toolkit, so the GPU test checks run-to-run and restart equality only, and prints all three.
- **CPU and GPU agree within a tolerance, not bit for bit.** Measured on an RTX 4080 against values up to 0.68:
  - one forward pass of the same checkpoint: largest difference 5.4e-7 with cuDNN, 1.2e-7 without (the test allows 1e-5);
  - 20 training steps on each device: 7.6e-3 with cuDNN, 7.7e-3 without (the test allows 5e-2).
- **CUDA generator:** an `MlGenerator` on `cuda:0` gives the same numbers from the same seed, and `Ml.manual_seed` seeds the default one.
- **Old archives:** `fixtures/archive_2_15.pt`, written by native C++ against an older package, loads with every value checked.
<!-- /unreleased -->
<!-- released:
- **Two runs:** byte-identical on the CPU and on `cuda:0`.
- **Restart:** resuming from the step-10 checkpoint in a new process repeats steps 11 to 20 bit for bit.
- **Inference:** a loaded model in a new process, in eval mode under no-grad, gives the same bits.
- **CPU thread count:** training bits depend on the intra-op thread count. The same count gives the same bits; 1, 2, 4 and 8 threads give four different results. Inference of this model does not depend on it: 1 to 24 threads give the same bits.
- **CPU kernels:** the instruction set changes the bits. `ATEN_CPU_CAPABILITY` (ATen's kernels), `MKL_CBWR` (MKL's code path) and `ONEDNN_MAX_CPU_ISA` each do. With all three pinned to AVX2 the bits still depend on the processor: every Intel model the test has run on (Core i7-13700K, Xeon Platinum 8370C and 8573C, Xeon 6975P-C) gives one set of bits and every AMD model (EPYC 7763, 9V45, 9V74) gives another (#1556). This is an observation on those seven models, not a guarantee for a vendor: which library takes the other path is not known. `repro_cpu.out` (Intel) and `repro_cpu_amd.out` (AMD) hold the bits of the 20 steps and the inference on one thread under those pins. Each is expected to change only when LibTorch or the bridge's numeric behaviour changes, and such a change goes in the release notes. Do not expect a model trained on one processor to be reproduced bit for bit on another.
- **GPU bits:** these depend on the GPU, the driver and the toolkit, so the GPU test checks run-to-run and restart equality only, and prints all three.
- **CPU and GPU agree within a tolerance, not bit for bit.** Measured on an RTX 4080 against values up to 0.68:
  - one forward pass of the same checkpoint: largest difference 1.2e-7 (the test allows 1e-5);
  - 20 training steps on each device: 7.7e-3 (the test allows 5e-2).
- **CUDA generator:** an `MlGenerator` on `cuda:0` gives the same numbers from the same seed, and `Ml.manual_seed` seeds the default one.
- **Old archives:** `fixtures/archive_2_15.pt`, written by native C++ against an older package, loads with every value checked.
-->

<!-- unreleased -->
CUDA operations under deterministic algorithms, from `gpu/determinism.out` (LibTorch 2.15, cuDNN 9.26; the table is the same with cuDNN off, `gpu/determinism_nocudnn.out`).
<!-- /unreleased -->
<!-- released:
CUDA operations under deterministic algorithms, from `gpu/determinism.out` (LibTorch 2.15, cuDNN off).
-->

These raise an error when the flag is on:
- `put_` with accumulate;
- `bincount` with weights, and `histc` on floats;
- `median` with indices;
- `embedding_bag` max backward;
- `nll_loss2d`, and `ctc_loss` backward;
- backward of `avg_pool3d`, `adaptive_avg_pool2d`, `adaptive_max_pool2d` and `max_pool3d`;
- `max_unpool2d`;
- backward of `upsample_bilinear2d`, `grid_sampler` and `replication_pad2d`.

These differ from run to run with the flag off, and are repeatable with it on: `index_add`, `scatter_add` and `cumsum`.

The rest repeat either way:
- `matmul`, `conv2d`, `conv_transpose2d`;
- `batch_norm`, `layer_norm`, `LSTM`, `GRU`;
- scaled dot-product attention, embedding, gather, cross entropy;
- `index_put_` with accumulate, and the backward of `index_add`;
- `max_pool2d`, nearest upsampling, `affine_grid`;
- dropout and sort.

In one run with the flag off, `put_`, `bincount`, and the `upsample_bilinear2d` and `grid_sampler` backwards also differed. These raise with the flag on.

## Ownership

`Tensor` holds a `shared` reference to a `nocopy` owner of one native
handle, whose `drop` releases it. Copying a `Tensor` (assignment, passing it,
storing it in a list or a tuple) shares the handle; the native tensor is
released once, when the last copy is gone. LibTorch's own reference counting
does the rest: a view such as a transpose holds its own native tensor on the
same storage, so it stays valid after the tensor it came from is dropped,
and a tensor copied to the host with `to(MlDevice.cpu())` is independent of
the GPU tensor. `Ml.live_tensors()` counts the native handles alive and is
meant for tests.

The `from_*` functions copy their input; no Iron memory is ever shared
with LibTorch. In the other direction a host view shares LibTorch's memory
with Iron, read-only, for as long as the view lives.

## The native boundary

The bridge (`lib/ml/bridge/iron_ml_bridge.cpp`, built into the package)
and its generated operator entries (`lib/ml/bridge/iron_ml_ops_*.cpp`)
export the C ABI in `src/stdlib/iron_ml_abi.h` and the generated
`iron_ml_ops_abi.h`, versioned by `IRON_ML_ABI_VERSION` (now <!-- unreleased -->28<!-- /unreleased --><!-- released: 11 -->) and by a
digest of the operator table: opaque reference-counted handles,
fixed-width integers and doubles, and pointer and length buffers. Every
entry point catches all C++ exceptions, returns a status, hands an owned
message to the caller (`iron_ml_string_free`) and leaves its output slots
empty on failure. `src/stdlib/iron_ml.c` adapts the ABI to Iron's runtime
types and checks the bridge's ABI version and operator digest <!-- unreleased -->before
every call that reports a status, once per process: under a bridge of
another ABI or operator table the first such call of the program, whatever
it is, and every later one returns a `Backend` error and the bridge is not
called.<!-- /unreleased --><!-- released: before the
first tensor is made. -->

## Building the bridge

For contributors: `src/ml/build_backend.sh` is what `iron ml install
--from-source` runs (installed as `lib/ml/build_backend.sh`). It builds the
bridge (`src/ml/bridge`) with LibTorch's own CMake configuration against
the pinned archive and installs a package, by default in `~/.iron/ml`:

```sh
sh src/ml/build_backend.sh --flavor cpu --archive libtorch-shared-with-deps-2.15.0+cpu.zip --prefix DIR
```

<!-- unreleased -->
A package is found by its bridge ABI number, so a change of the bridge
raises `IRON_ML_ABI_VERSION` in `src/stdlib/iron_ml_abi.h` and runs
`sh scripts/ml/bridge_sources.sh . --record`. The manifest of a package names
the digest of the sources it was built from (`bridge-sources`), and the ml
tests fail on a package built from other sources than the tree's. A change
that an installed package will do for, such as one of a comment, says so with
`--same-abi "why"`.
<!-- /unreleased -->

Without `--archive` it downloads the archive itself. The release workflow
builds the published bridges with `scripts/ml/release_bridge.sh`: the
same build, in the `manylinux_2_28` image on Linux (glibc 2.28), with the
CUDA toolkit components LibTorch's configuration needs installed there for
`cu132`, packed without LibTorch. `IRON_ML_URL` replaces the base URL the
compiler downloads bridges from, for testing with a local mirror
(`file:///.../`).

## Tests

`tests/integration/ml` holds the acceptance programs, run by ctest with the
label `ml`:

<!-- unreleased -->
The tests that need a CUDA device are skipped where there is none, which
is every CI runner. They are run together, by hand, on a machine with a
GPU: `scripts/ml/gpu_run.sh BUILD_DIR` runs each of them, counts a skipped
one as failed, and also checks that no parity case gives a value on the
CPU and an error on `cuda:0` except those listed with their cause in
`tests/integration/ml/gpu/cuda_gaps.txt`. It is a step of every release
(`docs/dev/ml-gpu-run.md`).

The ml test scripts run with a kernel cache of their own that starts
empty, so the operators LibTorch compiles on the device ([Operators
compiled on the device](#operators-compiled-on-the-device)) are compiled
in every run. A program built with AddressSanitizer for a CUDA device
needs `ASAN_OPTIONS=protect_shadow_gap=0`. Under AddressSanitizer or
ThreadSanitizer the sanitizer's `dlopen` searches from the program rather
than from the library that calls it, so cuDNN cannot load its own
libraries: the bridge sees that at start and runs with cuDNN off, unless
the package's `libtorch/lib` is on `LD_LIBRARY_PATH`.
<!-- /unreleased -->

- `test_ml_check_without_backend`: `iron check` of every program and of a
  project with no package, and the diagnostic of `iron build` against a
  package directory without a package;
- `test_ml_install`: installing on first use from a local mirror of fake
  archives (`file://` URLs and a stand-in for the CMake build): the first
  use installs, the second downloads nothing, a checksum mismatch fails
  and leaves nothing behind, parallel builds install once, a package of
  another ABI is reinstalled, offline mode names the command, a missing
  or mismatched bridge is built from source, `auto` with a stub `libcuda`
  of a new driver, an old one and none, `[ml] backend`, and `iron ml
  status`, `install` and `remove`;
- `test_ml_backend`: each program built, copied to another directory, run
  from `/` and compared with its `.out`; `iron run`; a two-file project.
  `element_types.iron` covers the element types, host views outliving their
  tensor, generators, Scalar results and factory options;
  `switches.iron` round-trips every switch and checks its errors and
  autocast; `repro.iron` checks two runs, a restart and a fresh
  inference, and on Intel and AMD x86-64 the bits of the golden for
  that vendor (`repro_cpu.out`, `repro_cpu_amd.out`);
  `archive_fixture.iron` reads the checked-in archive;
  `checkpoint_errors.iron` saves to a full device and past a file size
  limit (an error each time, with no partial file and the earlier file
  intact) and loads a model file with one changed byte (refused);
  `param_groups.iron` steps two parameter groups at their own rates,
  changes one rate, refuses a parameter in two groups,<!-- unreleased -->
  compares a group added to each kind of optimizer with one group of all
  the parameters and goes on from its file,<!-- /unreleased --> turns anomaly mode
  on and off, and continues a sampler loaded from an archive;<!-- unreleased -->
  `checkpoint_match.iron` loads files that differ from the module or the
  optimizer in every way of its matrix (a key missing or not in the
  module, another size, another element type, a value of another kind,
  a tensor that cannot be written in place, the state of another
  optimizer), each refused with nothing changed, and
  an Adam state written by C++ (`fixtures/optimizer_2_15.pt`);
  `tied.iron` lists a tied weight, a submodule under two parents and a
  buffer on two modules once, finds them under every name, saves every
  name and loads it back into the one tensor, saves and loads the state
  of each optimizer over the tied model and goes on as the saved one, and
  refuses a list holding one tensor twice in every constructor and in
  `add_param_group`;
  `amp.iron pytorch` prints the scaler's and the autocast regions' every
  step as `amp_pytorch.py` does and must equal what PyTorch 2.15.0 printed
  (`amp_pytorch.out`; `gpu/amp_pytorch_cuda.out` on `cuda:0`), and
  `amp.iron checks` the scaler's errors, copies, checkpoints and the early
  exits from a region;
  `class_labels.iron` passes target labels outside the classes to the
  CTC operators and module (refused, padding ignored) and to the other
  losses that take class indices; `jit.iron pytorch` runs the TorchScript
  archives PyTorch 2.15.0 wrote (`fixtures/jit_*.pt`, made by
  `fixtures/make_jit_fixtures.py`) and must print what PyTorch printed
  (`jit_pytorch.out`; `gpu/jit_pytorch_cuda.out` on `cuda:0`), and
  `jit.iron checks` the errors of loading and calling, copies, saving,
  freezing, attributes and values (`jit.out`); `pickle.iron pytorch`
  reads the files `torch.save` wrote with PyTorch 2.15.0
  (`fixtures/pickle_*.pt`, made by `fixtures/make_pickle_fixtures.py`) and
  must print what `torch.load` printed (`pickle_pytorch.out`;
  `gpu/pickle_pytorch_cuda.out` on `cuda:0`), and `pickle.iron checks` the
  errors, a `state_dict` copied into a model and saving (`pickle.out`);<!-- /unreleased -->
- `test_ml_backend_asan`: the same programs under AddressSanitizer, with
  leak checking on;
- `test_ml_backend_tsan`: `data_workers.iron` and `hook_threads.iron` under
  ThreadSanitizer. The Iron side is instrumented (the loader, its worker
  tasks and the channels between them; hooks and custom functions run by
  two threads at once and released on another thread than the one that
  made them); LibTorch is not;
<!-- unreleased -->
- `run_ml_tests.sh IRON SRC_DIR --big`, by hand only: `big_archive.iron`
  saves a tensor of 4.6 GB between two small ones and loads all three in
  another process, and one changed byte past 4 GiB, in the large record or
  in the one after it, is an error. It takes 10 GB of memory and 5 GB of
  `TMPDIR`;
<!-- /unreleased -->
- `test_ml_gpu`: the CUDA package on a GPU (device name, autograd on
  `cuda:0`, CPU and GPU results within tolerance, GPU faster than CPU on a
  4096 x 4096 matmul, a host copy outliving its GPU owner, a missing device
  index), and `gpu/gpu_train.iron`: a model moved to the GPU trains with
  Adam like the same model on the CPU, a model and an optimizer saved on
  the GPU resume on the CPU (`MlInputArchive.load_from_to`), a model saved
  on the CPU loads on the GPU, and a data loader with workers feeds the GPU.
  `repro.iron` on `cuda:0` (two runs, a restart, a fresh inference, and the
  CPU and GPU tolerance), `gpu/switches_gpu.iron` (the cuBLAS setting
  before and after the first CUDA work, the CUDA generator, autocast) and
  `gpu/determinism.iron` (the table above)<!-- unreleased -->, `amp.iron` on `cuda:0`, and
  `frontend/amp.iron` against its C++ twin on `cuda:0`, and `tied.iron`,
  `jit.iron` and `pickle.iron` on `cuda:0`. `gpu/nvrtc.iron`:
  the operators LibTorch compiles on the device against the CPU, and the
  same program against the package without `libnvrtc-builtins` (each of
  them returns a short error that says how to install it, the rest
  runs). `gpu/cudnn.iron`: cuDNN's
  kernels against the CPU with TF32 on and off, Float16, BFloat16,
  channels-last, benchmark mode, repeatability. Then the same package
  without cuDNN's libraries: `gpu/cudnn_absent.iron` (each of cuDNN's own
  operators returns an error and the process goes on; the operators that
  would pick cuDNN agree with the CPU), `gpu/switches_gpu.iron`,
  `gpu/determinism.iron` and `gpu/gpu_train.iron` again<!-- /unreleased -->. Set `IRON_ML_EXPECT_GPU` to
  require a device name;
<!-- unreleased -->
- `test_ml_gpu_asan`, `test_ml_gpu_tsan`: the programs of `test_ml_gpu`
  under AddressSanitizer with leak checking, and under ThreadSanitizer
  (the Iron side is instrumented, LibTorch is not; on a CUDA device hooks,
  custom functions and loss closures run on LibTorch's device thread);
- `test_ml_parity_gpu_asan`, `test_ml_parity_gpu_tsan`: the parity cases
  on `cuda:0` with the Iron side under AddressSanitizer and under
  ThreadSanitizer;
<!-- /unreleased -->
- `test_ml_prune_parity`: every `import ml` program in the repository
  gives the same diagnostics and the same C (but for the unused
  declarations of left-out operators) with the generated operators it
  names as with all of them, and with a backend package the programs
  with a `.out` print and exit the same both ways;
- `test_ml_check_budget`: <!-- unreleased -->a performance check run by
  hand (`scripts/perf_manual.sh -- -R '^test_ml_check_budget$'`), not part
  of the suite: `ironc check` on each of twelve `import ml` programs stays
  within its budget in instructions (callgrind; 3,170 million for
  `check_only.iron` when the whole operator file was checked). The budgets
  and the counts measured on main are in `docs/dev/ci-gates.md`;<!-- /unreleased --><!-- released: `ironc check` on `check_only.iron` stays within
  800 million instructions (callgrind; 3,170 million when the whole
  operator file was checked); -->
- `test_ml_ops_generated`: regenerating the operator layer gives no diff;
- `test_ml_inventory_pin`: the inventory lists exactly the overloads of the
  installed package's LibTorch (the `ml` workflow also checks it against
  the upstream schema files);
- `test_ml_frontend_inventory`, `test_ml_frontend_inventory_pin`: the
  frontend inventory against the standard library and the tests, and with
  a package against its module and optimizer headers;
- `test_ml_parity`, `test_ml_parity_asan`, `test_ml_parity_gpu`: the parity
  cases (under AddressSanitizer with leak checking on);
<!-- unreleased -->
- `test_ml_frontend_gpu`, `test_ml_frontend_gpu_asan`,
  `test_ml_frontend_gpu_tsan`: the programs of `test_ml_frontend` and
  their C++ twins on `cuda:0` (each takes the device as its last
  argument), then with the Iron side under AddressSanitizer with leak
  checking and under ThreadSanitizer ("Frontend coverage on CUDA" above);
<!-- /unreleased -->
- `test_ml_frontend`, `test_ml_frontend_asan`: each program in
  `tests/integration/ml/frontend` and its C++ twin (`NAME_ref.cpp`) print
  the same lines. `autograd` covers first and second derivatives, a supplied
  gradient, graph retention, chosen and unused inputs, and the guards on an
  early return, two in one scope, and nested no-grad inside inference mode.
  `modules` covers the remaining modules, initializations and parameter
  utilities: each layer's output, the gradients of its input and
  parameters, its buffers, and training and evaluation mode where they
  differ. <!-- unreleased -->`amp` trains under autocast with `MlGradScaler`, clipping and a
  batch holding an inf, against a C++ transcription of PyTorch's
  `torch.amp.GradScaler` and `torch.autocast` (`amp_ref.cpp`). `tied`
  trains a model with a tied weight and a submodule under two parents with
  Adam and SGD, saves it and its optimizer, and goes on in a second process
  from both files; `tied_ref.cpp` removes LibTorch's duplicate names from
  its parameter list itself, and the writing must also print what PyTorch
  2.15.0 printed (`tied_pytorch.out`, recorded by `tied_pytorch.py` on an
  Intel processor with the CPU kernels pinned to AVX2, and compared under
  those pins on such a processor only; the `--gpu` run compares the two
  sides on `cuda:0` only). `jit` loads a TorchScript LSTM PyTorch saved and
  compares its forward, a training step's gradients and a frozen copy with
  `torch::jit::load` in C++, and each side loads the file the other
  saved. `pickle` writes a nested value with `Ml.pickle_save` and
  `torch::pickle_save`, and each side reads both. `nodes` puts hooks on
  autograd nodes and on leaves and queues callbacks, against
  `Node::add_pre_hook`, `add_post_hook` and `Engine::queue_callback`.<!-- /unreleased --> Every comparison is of bits, without a tolerance: both sides
  run the same LibTorch kernels on one thread from the same seeds.
  For `serialize`, each side writes an archive and reads both, so a C++
  archive reads in Iron and the reverse. `nn` builds an Iron-defined model
  and the built-in layers from the same seed as its C++ twin (same
  parameters, outputs, gradients, clipped gradients, initializations),
  saves the model, and loads each side's checkpoint into a model made from
  another seed with both. `data` compares the samplers' orders, loaders
  with Normalize and Stack (two workers, and the calling thread) over two
  epochs from the same seed, an Iron-defined dataset with workers in any
  order, MNIST read from idx files, and a sampler saved mid-epoch and
  resumed in a second process.

<!-- unreleased -->
The parity cases (`src/ml/gen/parity_cases.txt`) call generated overloads
twice: through `import ml` (`tests/integration/ml/parity/parity.iron`) and
through LibTorch's C++ operator (`parity_ref.cpp`), both generated.
`run_parity.sh` builds both against the same package, runs them on the CPU
or on CUDA device 0, and requires every case to print the same lines: each
result's sizes, strides, storage offset, element type, device,
`requires_grad`, which inputs it aliases and the bits of every value; the
inputs an in-place or out call changed; gradients after a backward pass;
and the error kind and message of expected failures. 156 hand-written cases
cover tensor and Scalar overloads, options, broadcasting, strided inputs,
in-place and out forms, tuples and lists of results, optional tensors and
`Tensor?[]` indices, factories with options and generators, views and
aliasing, autograd and errors; generated cases add every other declared
overload, with a value for each required argument chosen by its type and
name (`auto_value` in `ml_parity.py`: 3x3 tensors, indices 0 to 2, masks,
small sizes and dims, `null` for optionals), except those `auto-skip`
lines name: factories of uninitialized memory, the MIOpen kernels (no
package ships them), and calls that crash
LibTorch 2.15 itself with the automatic arguments. Many generated cases
end in an error from a shape or type check; the comparison is the same,
the error kind and message must agree. A verdict per
case is written to `$IRON_ML_PARITY_EVIDENCE.<device>.txt`, and each covered overload is
`verified` in the inventory, with its case names.
<!-- /unreleased -->
<!-- released:
The parity cases (`src/ml/gen/parity_cases.txt`) call generated overloads
twice: through `import ml` (`tests/integration/ml/parity/parity.iron`) and
through LibTorch's C++ operator (`parity_ref.cpp`), both generated.
`run_parity.sh` builds both against the same package, runs them on the CPU
or on CUDA device 0, and requires every case to print the same lines: each
result's sizes, strides, storage offset, element type, device,
`requires_grad`, which inputs it aliases and the bits of every value; the
inputs an in-place or out call changed; gradients after a backward pass;
and the error kind and message of expected failures. 131 hand-written cases
cover tensor and Scalar overloads, options, broadcasting, strided inputs,
in-place and out forms, tuples and lists of results, optional tensors and
`Tensor?[]` indices, factories with options and generators, views and
aliasing, autograd and errors; generated cases add every other declared
overload, with a value for each required argument chosen by its type and
name (`auto_value` in `ml_parity.py`: 3x3 tensors, indices 0 to 2, masks,
small sizes and dims, `null` for optionals), except those `auto-skip`
lines name: factories of uninitialized memory, the cuDNN and MIOpen
kernels (the packages do not ship their libraries), and calls that crash
LibTorch 2.15 itself with the automatic arguments. Many generated cases
end in an error from a shape or type check; the comparison is the same,
the error kind and message must agree. A verdict per
case is written to `$IRON_ML_PARITY_EVIDENCE.<device>.txt`, and each covered overload is
`verified` in the inventory, with its case names.
-->

The backend tests run offline: they never install a package, exit as
skipped without one, and the GPU tests without a CUDA package or a visible
device, so the ordinary suite needs neither LibTorch nor a GPU. The `ml`
workflow installs the CPU package through the first-use path, building
the bridge of the tree under test from a cached archive.
