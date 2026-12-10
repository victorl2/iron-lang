# The `ml` module

`import ml` gives Iron programs tensors and automatic differentiation backed
by [LibTorch](https://docs.pytorch.org/cppdocs/), the C++ distribution of
PyTorch. This is the first milestone of issue #1100: the native boundary, the
ownership model, a small set of operations on the CPU and on CUDA devices,
and the backend packages. The full operator set is generated in a later
milestone (see the [design note](plans/2026-12-08-libtorch-stdlib-design.md)).

<!-- doctest-skip: building needs an ml backend package (LibTorch), see "Installing a backend" -->
```iron
import ml

func main() {
    match Ml.from_floats([1.0, 2.0, 3.0], [3], MlDevice.cpu()) {
        MlResult.Ok(x) -> {
            val leaf = x.set_requires_grad(true)
            match x.mul_tensor(x) {
                MlResult.Ok(sq) -> {
                    match sq.sum() {
                        MlResult.Ok(total) -> {
                            val err = total.backward()
                            match total.item() {
                                MlResult.Ok(v) -> println("sum of squares {v}")   // 14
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
against a pinned LibTorch, with LibTorch itself. Build one once per machine:

```sh
sh "$(dirname "$(command -v iron)")/../lib/ml/build_backend.sh"                 # CPU
sh "$(dirname "$(command -v iron)")/../lib/ml/build_backend.sh" --flavor cu132  # CUDA 13.2
```

The script downloads the LibTorch archive named in `lib/ml/libtorch.pin`
(or uses `--archive FILE`), checks its SHA-256, builds the bridge with
LibTorch's own CMake configuration and installs the package in
`~/.iron/ml/libtorch-<version>-<flavor>-abi<N>`. It needs CMake and a C++20
compiler; the CUDA flavor also needs the CUDA toolkit. Python is not used.

| Host | Flavor | LibTorch | Archive |
| --- | --- | --- | --- |
| Linux x86-64 | `cpu` | 2.15.0 | `libtorch-shared-with-deps-2.15.0+cpu.zip` (C++11 ABI, glibc 2.28) |
| Linux x86-64 | `cu132` | 2.15.0 | `libtorch-shared-with-deps-2.15.0+cu132.zip` (CUDA 13.2) |
| macOS arm64 | `cpu` | 2.15.0 | `libtorch-macos-arm64-2.15.0.zip` |

Without a package, `iron build` and `iron run` stop before compiling:

```
error: `import ml` needs the ml backend package (LibTorch 2.15.0, bridge ABI 1, linux-x86_64), and there is none in ~/.iron/ml/libtorch-2.15.0-cpu-abi1
```

followed by the command that builds one.

### Choosing a package

`IRON_ML_BACKEND` selects the package:

- unset: the first installed flavor, in the order of `libtorch.pin` (`cpu`
  first);
- a flavor name such as `cu132`: that flavor's package in `~/.iron/ml`;
- a path (anything containing `/`): that package directory.

The compiler checks the package's `manifest.txt` against the compiler: the
bridge ABI and host must match, and the LibTorch version must be the pinned
one (a mismatch is only a warning for an explicit directory). The manifest
also records the flavor, the CUDA version the package was built for, the
CUDA toolkit used, the target triple, the C++ standard library ABI, the
compiler and the library paths.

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
returns `MlError?`, null on success. Nothing in the module panics on a
LibTorch error: the C++ exception is caught in the bridge and arrives as a
value.

`MlError` has `kind: MlErrorKind`, `op` (for example `"Tensor.matmul"`) and
`message` (LibTorch's message without its C++ backtrace). The kinds follow
LibTorch's exception types: `Torch`, `Index`, `Value`, `Type`,
`NotImplemented`, `OutOfMemory`, and three the bridge raises itself:
`InvalidArgument` (for example sizes that do not match the values),
`Backend` (a bridge whose ABI does not match the compiler) and
`DeviceUnavailable`.

### Devices and dtypes

`MlDevice.cpu()` and `MlDevice.cuda(index)` name a device; `device.to_string()`
gives `cpu` or `cuda:0`. Requesting CUDA with a CPU package, with no visible
GPU, or with an index past the last device returns a `DeviceUnavailable`
error. `Ml.cuda_is_available()`, `Ml.cuda_device_count()` and
`Ml.cuda_device_name(index)` describe the devices; `Ml.synchronize(device)`
waits for queued GPU work (needed when timing). `Ml.backend_kind()` is `cpu`
or `cuda`, and `Ml.backend_version()` the LibTorch build (`2.15.0+cpu`).

`MlDtype` is `Float32`, `Float64` or `Other`; `dtype_name()` gives
LibTorch's name for any dtype.

### Creating tensors

| Function | Meaning |
| --- | --- |
| `Ml.from_floats(values: [Float], sizes: [Int], device)` | a `Float64` tensor holding a copy of `values` |
| `Ml.rand(sizes, dtype, device)` | uniform values in [0, 1) |
| `Ml.manual_seed(seed)` | seed LibTorch's generators |

### Tensor

| Method | Result |
| --- | --- |
| `dim()`, `numel()`, `sizes()`, `strides()`, `storage_offset()`, `is_contiguous()` | shape and layout |
| `is_alias_of(other)` | whether the two share storage |
| `device()`, `dtype()`, `dtype_name()` | placement and element type |
| `item()` | `MlResult[Float]` of a one-element tensor |
| `to_list()` | `MlResult[[Float]]`: the values in row-major order, copied to the host |
| `requires_grad()`, `set_requires_grad(flag)` | autograd leaf flag; the setter returns the same tensor |
| `backward()` | `MlError?` |
| `grad()` | `Tensor?`: the accumulated gradient, null before a backward pass |
| `add_tensor`, `add_scalar`, `sub_tensor`, `mul_tensor`, `mul_scalar`, `pow_scalar`, `square`, `abs`, `matmul` | arithmetic, with LibTorch's broadcasting |
| `sum()`, `mean()`, `max()` | reduction to one element |
| `transpose(dim0, dim1)` | a view |
| `clone()`, `detach()` | a copy; a tensor outside the autograd graph sharing storage |
| `to(device)`, `to_dtype(dtype)` | a converted tensor |
| `allclose(other, rtol, atol)` | `MlResult[Bool]` |

Each LibTorch overload has its own name (`add_tensor` and `add_scalar`)
because Iron has no overloading or default arguments.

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

`from_floats` copies its input; no Iron memory is ever shared with
LibTorch.

## The native boundary

The bridge (`lib/ml/bridge/iron_ml_bridge.cpp`, built into the package)
exports the C ABI in `src/stdlib/iron_ml_abi.h`, versioned by
`IRON_ML_ABI_VERSION` (now 1): opaque reference-counted handles,
fixed-width integers and doubles, and pointer and length buffers. Every
entry point catches all C++ exceptions, returns a status, hands an owned
message to the caller (`iron_ml_string_free`) and leaves its output slots
empty on failure. `src/stdlib/iron_ml.c` adapts the ABI to Iron's runtime
types and checks the bridge's ABI version before the first tensor is made.

## Tests

`tests/integration/ml` holds the acceptance programs, run by ctest with the
label `ml`:

- `test_ml_check_without_backend`: `iron check` of every program and of a
  project with no package, and the diagnostic of `iron build`;
- `test_ml_backend`: each program built, copied to another directory, run
  from `/` and compared with its `.out`; `iron run`; a two-file project;
- `test_ml_backend_asan`: the same programs under AddressSanitizer, with
  leak checking on for the creation and destruction loop;
- `test_ml_gpu`: the CUDA package on a GPU (device name, autograd on
  `cuda:0`, CPU and GPU results within tolerance, GPU faster than CPU on a
  4096 x 4096 matmul, a host copy outliving its GPU owner, a missing device
  index). Set `IRON_ML_EXPECT_GPU` to require a device name.

The backend tests exit as skipped without a package, and the GPU test
without a CUDA package or a visible device, so the ordinary suite needs
neither LibTorch nor a GPU.
