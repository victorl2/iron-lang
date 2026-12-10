# The `ml` module

`import ml` gives Iron programs tensors and automatic differentiation backed
by [LibTorch](https://docs.pytorch.org/cppdocs/), the C++ distribution of
PyTorch. The native boundary, the ownership model and the backend packages
came with the first milestone of issue #1100. The second milestone added the
operators, generated from LibTorch's own schemas, with an inventory of every
upstream overload (see [Operators](#operators) and the
[design note](plans/2026-12-08-libtorch-stdlib-design.md)).

<!-- doctest-skip: building needs an ml backend package (LibTorch), see "Installing a backend" -->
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
error: `import ml` needs the ml backend package (LibTorch 2.15.0, bridge ABI 3, linux-x86_64), and there is none in ~/.iron/ml/libtorch-2.15.0-cpu-abi3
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

### Devices, element types and options

`MlDevice.cpu()` and `MlDevice.cuda(index)` name a device; `device.to_string()`
gives `cpu` or `cuda:0`. Requesting CUDA with a CPU package, with no visible
GPU, or with an index past the last device returns a `DeviceUnavailable`
error. `Ml.cuda_is_available()`, `Ml.cuda_device_count()` and
`Ml.cuda_device_name(index)` describe the devices; `Ml.synchronize(device)`
waits for queued GPU work (needed when timing). `Ml.backend_kind()` is `cpu`
or `cuda`, and `Ml.backend_version()` the LibTorch build (`2.15.0+cpu`).

LibTorch's CUDA archive ships the front library of cuDNN without the
engine libraries it loads on first use, so a cuDNN operation (a convolution
on a GPU, for example) would end the process. When the bridge loads and
those libraries cannot be found, it turns cuDNN off and LibTorch runs its
own CUDA kernels instead; installing cuDNN 9 where the dynamic loader finds
it (`libcudnn_graph.so.9`) turns it back on.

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
  var o = MlSumDimIntlistOptions.defaults()
  o.keepdim = true
  val s = x.sum_dim_intlist_with([0], o)
  ```

  The options object is `Ml` plus the name in camel case plus `Options`
  (`MlAllcloseOptions`). The element type, layout, device and pinning group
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

### Inventory and coverage

`src/ml/gen/inventory.tsv` lists every overload LibTorch 2.15.0 registers
(its `RegistrationDeclarations.h`: 3110 schemas), with the upstream schema,
variants, module, autograd formula and tags, and a status:

| Status | Count | Meaning |
| --- | --- | --- |
| `verified` | 2192 | declared in Iron and compared with native C++ by a parity case |
| `generated` | 58 | declared in Iron; the bridge compiles against the typed operator |
| `handwritten` | 4 | bound by `ml.iron` (`dim`, `numel`, `storage_offset`, `is_contiguous`) |
| `deferred` | 0 | every type maps and the bridge entry is compiled, but `policy.txt` leaves it undeclared (none now) |
| `adapter` | 0 | a type the generator cannot map yet (none now) |
| `skipped` | 856 | outside the public C++ API (names starting with `_`), or skipped by `policy.txt` with a reason: the six `set` overloads taking a `Storage` and `record_stream` (Iron has no `Storage` or `Stream` type) |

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
`iron_ml_ops_abi.h`, versioned by `IRON_ML_ABI_VERSION` (now 3) and by a
digest of the operator table: opaque reference-counted handles,
fixed-width integers and doubles, and pointer and length buffers. Every
entry point catches all C++ exceptions, returns a status, hands an owned
message to the caller (`iron_ml_string_free`) and leaves its output slots
empty on failure. `src/stdlib/iron_ml.c` adapts the ABI to Iron's runtime
types and checks the bridge's ABI version and operator digest before the
first tensor is made.

## Tests

`tests/integration/ml` holds the acceptance programs, run by ctest with the
label `ml`:

- `test_ml_check_without_backend`: `iron check` of every program and of a
  project with no package, and the diagnostic of `iron build`;
- `test_ml_backend`: each program built, copied to another directory, run
  from `/` and compared with its `.out`; `iron run`; a two-file project.
  `element_types.iron` covers the element types, host views outliving their
  tensor, generators, Scalar results and factory options;
- `test_ml_backend_asan`: the same programs under AddressSanitizer, with
  leak checking on;
- `test_ml_gpu`: the CUDA package on a GPU (device name, autograd on
  `cuda:0`, CPU and GPU results within tolerance, GPU faster than CPU on a
  4096 x 4096 matmul, a host copy outliving its GPU owner, a missing device
  index). Set `IRON_ML_EXPECT_GPU` to require a device name;
- `test_ml_ops_generated`: regenerating the operator layer gives no diff;
- `test_ml_inventory_pin`: the inventory lists exactly the overloads of the
  installed package's LibTorch (the `ml` workflow also checks it against
  the upstream schema files);
- `test_ml_parity`, `test_ml_parity_asan`, `test_ml_parity_gpu`: the parity
  cases (under AddressSanitizer with leak checking on).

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

The backend tests exit as skipped without a package, and the GPU tests
without a CUDA package or a visible device, so the ordinary suite needs
neither LibTorch nor a GPU.
