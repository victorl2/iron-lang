# A native ML standard library for Iron

**Design proposal, 2026-12-08.** An Iron programmer should be able to write `import ml`, define a model in Iron, train it, save a checkpoint, and run inference in a native executable. The compiler and editor ship the Iron declarations. Programs that import the module link a versioned native bridge and LibTorch. Python is optional for maintainers generating bindings and is unnecessary to build or run an application from a released Iron ML package.

## What full support means

Compatibility has three coordinates: the upstream release, the public API, and the target/backend build. This design uses **LibTorch 2.15.0** as its first reference. An Iron release can claim full support for a particular build when every public operator overload and public frontend capability applicable to that build has a typed Iron equivalent and verification evidence. Iron names and calling conventions may differ. A combination with missing functionality ships as partial, with the gaps listed. Private implementation helpers and Python-only facilities are outside the public C++ contract. Deprecated public facilities remain in scope while present in the pin. [Upstream release](https://github.com/pytorch/pytorch/releases/tag/v2.15.0) · [C++ API](https://docs.pytorch.org/cppdocs/)

### Measured starting inventory

At upstream commit `31a77fc9c0a7c6fff15a1ff58c743f53b1a9d457`, the native schema file contains **2,590 explicit declarations and 1,558 distinct base names**. For example, `add.Tensor`, `add.Scalar`, and `add.out` count as three declarations. Of the 2,590 entries, 494 specify `autogen` and 31 specify `manual_cpp_binding: true`. The 494 count is the number of input records requesting generation. The generated overloads, build-specific registrations, private operators, and C++ frontend all affect the eventual public API inventory. [Pinned native schemas](https://github.com/pytorch/pytorch/blob/v2.15.0/aten/src/ATen/native/native_functions.yaml)

The pinned source tree contains **160 `.h` files** below `torch/csrc/api/include/torch/`. The counts are 83 in `nn/`, 33 in `data/`, 11 in `optim/`, four in `serialize/`, 25 directly in the root, and four across `detail/`, `nativert/`, and `python/`. These counts locate the review work. A single header can publish several classes or re-export declarations from another tree. Autograd, ATen, c10, distributed, model runtimes, and device-specific APIs require inspection beyond this directory. [Pinned frontend headers](https://github.com/pytorch/pytorch/tree/v2.15.0/torch/csrc/api/include/torch)

To reproduce the schema counts in a checkout of the pinned PyTorch release:

```sh
ruby -ryaml -e '
  rows = YAML.safe_load(File.read(ARGV.fetch(0)))
  ids = rows.map { |row| row.fetch("func").split("(", 2).first }
  puts [ids.uniq.size, ids.map { |id| id.split(".", 2).first }.uniq.size,
        rows.count { |r| r.key?("autogen") }, rows.count { |r| r["manual_cpp_binding"] }].join(" ")
' aten/src/ATen/native/native_functions.yaml
```

### Coverage contract

| Surface | Iron capability | Example acceptance case |
| --- | --- | --- |
| Tensor and c10 value types | Construct, inspect, slice, move and convert tensors. Represent dtype, layout, memory format, device, generator, scalar and symbolic dimensions. Preserve undefined tensors and optionals as distinct states where upstream distinguishes them. | Transpose a tensor, inspect its sizes and strides, drop its original owner and read the view. |
| ATen operators | Generate typed bindings for overloads, defaults, functional, in-place and output forms. Cover dense, sparse, nested, quantized, complex, random, linear algebra, FFT and special operations where provided. | Exercise tensor/scalar addition, a caller-provided output tensor, optional tensor indices, and both results of `max.dim`. |
| Autograd | Gradients, backward with supplied gradient, graph retention, higher-order gradients, custom differentiation, hooks and scoped gradient modes. | Compare first and second derivatives with native C++. Drop a scoped guard on early return and check that gradient mode is restored. |
| Neural networks | Bind modules, functional calls, options, initialization, parameters, buffers, containers, train/eval modes and user-defined Iron modules. | Compose two layers in Iron, register parameters, verify recursive enumeration and evaluate after changing mode. |
| Training | Optimizers, parameter groups, closures, optimizer state, available schedulers, datasets, samplers, transforms, batch collation and data loaders. | Train with Adam on deterministic data. Save and resume with identical next-step parameters. Exercise an Iron-defined dataset through worker shutdown. |
| Serialization and inference | Tensor, module and optimizer archives. Inventory model loading and execution APIs shipped in the pin, including supported TorchScript and exported-model runtimes. Name supported artifact formats and their producers. | Read an archive written by C++ and the reverse. Load an independently produced model with each advertised loader and compare predictions. |
| Devices and execution | Device selection, transfers, synchronization, streams/events, RNG, precision modes and backend-specific APIs exposed in the selected distribution. | Compare a computation on CPU and each advertised accelerator with dtype-appropriate tolerances. Verify an unavailable device produces a recoverable error. |
| Distributed and parallel | Cover public C++ process groups, collectives, asynchronous work and parallel utilities available in the build. | Two processes perform an all-reduce. Exercise wait, error propagation and shutdown while a work handle exists. |
| Extensions, callbacks and runtime tools | Discover and call registered custom operators by schema, support operator registration from Iron, and inventory the public profiling and runtime-control APIs. Document how a C++ extension supplies concrete specializations for application-defined C++ templates. | Load a separately built operator, invoke its named overload, register an Iron callback, and verify callback ownership and error propagation. |

### How to audit a release

1. Build the inventory from the pinned schema source **after upstream code generation**, the registered operator schemas of each reference distribution, and the public C++ declarations in its installed headers. Compare all three. Some public frontend methods have no dispatcher schema. Keep entries unique by qualified operator name and overload, or by qualified frontend declaration and canonical signature. Record the full signature so a changed default, alias annotation or return type appears in the release diff.
2. Give each entry an Iron name or documented semantic equivalent, classification, target/backend applicability, and evidence. Use distinct states for **verified typed binding**, **implemented but unverified**, **dynamic-call only**, **missing**, **unavailable in this upstream build**, and **outside the public C++ contract**. An exclusion needs a source reference. Public templates need an Iron generic, interface or callback equivalent covering their public behavior. A user-written C++ shim is an extension path and receives no typed-binding credit.
3. Publish counts by surface and target. The denominator includes every applicable public entry, including missing and dynamic-only entries. Count one verified entry per overload even if multiple Iron convenience methods expose it. Track runtime registration coverage separately. Discovered public entries without a classification block a full-support claim.
4. On upgrade, diff new, changed and removed entries against the previous inventory. Compile generated bindings against the exact target headers and run behavior checks against that distribution. Keep a per-release mapping for renamed Iron methods and publish any source or checkpoint compatibility changes.

## Calling LibTorch from Iron

**Public API.** Use `import ml`, a `Tensor` type, and types with qualified-by-convention names such as `MlDevice`, `MlTensorOptions` and `MlError`. Iron imports share a package namespace. Reserve short names deliberately. Iron also lacks overloaded functions and default parameters. Derive distinct, stable names from upstream schemas, and provide named option constructors carrying upstream defaults. For example, the proposed `Tensor.add_tensor` and `Tensor.add_scalar` map to different upstream overloads. The generated API must diagnose a name collision during generation. Return tuples for multiple fixed results and typed collections for variable results. [Iron function declarations and imports](../language_definition.md)

**Native boundary.** Compile the bridge as C++ against the selected LibTorch distribution. Expose a versioned C ABI with opaque handles, fixed-width scalars, and pointer/length buffers. Generated wrappers may call the corresponding typed C++ operation directly. A separate boxed-call interface looks up the full operator name and overload and marshals schema values for runtime extensions. Frontend classes, virtual methods and templates need dedicated adapters. Keep ML operator names out of the compiler's type checker. [Dispatcher overview](https://docs.pytorch.org/tutorials/advanced/dispatcher.html)

**Ownership.** The Iron tensor owns a reference to a native tensor handle. A copied Iron reference keeps the handle alive, a view holds its own LibTorch tensor referencing the shared storage, and an explicit tensor clone copies data according to LibTorch semantics. Use an Iron reference-counted owner with a single drop action. Borrow input arrays for the duration of synchronous calls. Return owned results and retain anything an asynchronous operation, hook or data-loader worker may use later. Start host-array constructors with a copy. Expose zero-copy only with an owner retained until the final storage deleter runs. Treat device memory as device memory throughout. Test the owner through Iron assignment, list insertion, tuple returns and scope exit before generating the rest of the API.

**Failure and threading.** Every fallible C entry point catches C++ exceptions, returns an explicit status and transfers an owned error message. On failure it releases partially built results and leaves output slots empty. Surface the operation name and upstream message through a typed Iron result. Callback trampolines carry a context, an explicit release operation, and a defined policy for foreign worker threads. Test callback cancellation and shutdown before freeing the context. Grad-mode and stream guards are thread-local and must be restored on their creating thread.

## Compiler, editor and distribution

| Integration | Proposed behavior |
| --- | --- |
| Source and tooling | Ship generated declarations with Iron. Recognize the module in the resolver, source prepending for builds and analysis, and LSP import completion. `iron check` and editor completion should work before installing the native backend. Verify single-file consumers, multi-file projects and libraries with a transitive ML dependency. |
| Host build and execution | An ML import activates an optional backend package containing the bridge and a manifest for the matching LibTorch distribution. Use upstream's CMake configuration when building the bridge. Record the bridge ABI, upstream version, target triple, C++ runtime/ABI, build configuration, backend and library paths. Resolve transitive libraries and loader paths for installed binaries as well as `iron run`. |
| Native bundle and cross builds | Validate the package against the actual linker and target runtime. In particular, Iron's static musl cross runtime and a Linux glibc LibTorch binary require different target packages. Windows also needs a compatible CRT and DLL deployment. Missing or mismatched packages should produce a diagnostic naming the requested tuple. Treat web support as a separate target requiring a compatible upstream runtime. |
| Packaging and rollout | Ship common CPU packages first. Test macOS arm64 CPU and Linux x86-64 CPU as the first proposed targets. Qualify MPS, CUDA, ROCm, XPU, Windows and other configurations individually according to upstream availability and hardware tests. Report build support, device availability and per-operation kernel support separately. |

Existing integration points include [native import detection and target linking](../../src/cli/build.c), [stdlib prepending for analysis](../../src/analyzer/stdlib_prepend.c), [module resolution](../../src/analyzer/resolve.c), and [LSP completions](../../src/lsp/facade/edit/complete/buckets.c). LibTorch publishes the headers, libraries and CMake configuration needed to build a native bridge. [Upstream installation guide](https://docs.pytorch.org/cppdocs/installing.html)

## Implementation order and release evidence

1. **Prove the boundary on CPU.** An installed `iron` checks, builds and runs a standalone `import ml` project. Construct a tensor, multiply it, sum it and read the scalar. For a leaf containing `[1, 2, 3]`, summing its square must return 14 and backward must produce `[2, 4, 6]`. Verify recoverable shape errors, view lifetimes, repeated creation/destruction, and execution of the installed binary outside its build directory.
2. **Generate operator bindings and the coverage report.** Start with the representative overloads above. Add lists, optional and nested values, symbolic sizes, mutation and multiple returns. Compare shape, stride, dtype, device, aliases, numerical results and expected failures to the same operations in native C++. Validate signatures mechanically for every generated entry and retain per-entry test evidence.
3. **Train and restore an Iron-defined model.** Deliver frontend adapters for modules, optimizers, datasets, callbacks and serialization. Demonstrate a deterministic training step, an optimizer checkpoint round trip, and inference in a second process using the saved model. The [C++ frontend tutorial](https://docs.pytorch.org/tutorials/advanced/cpp_frontend.html) provides a native reference workflow.
4. **Qualify advanced APIs and target packages.** Run backend, distributed, customization and model-runtime tests on their actual targets. Test package mismatch diagnostics, projects without ML, and an upgrade across two pins. Publish the audited compatibility matrix with each release.

The measured baseline describes upstream source. Iron binding coverage, runtime parity and platform availability are implementation milestones. The first CPU training example earns a working preview. The release inventory and target tests determine when Iron can claim full coverage.

## Milestone 1 decisions (2026-12-09)

The CPU boundary and a CUDA package landed as described in [docs/ml.md](../ml.md). Where this note left a choice open, the simplest option that keeps the later milestones possible was taken:

- **Result type.** Operations return `MlResult[T]` rather than a general `Result`, because imported names share one namespace and `Result`, `Ok` and `Err` collide with user code and other modules. Operations with no value return `MlError?`: a `Void` payload cannot be constructed.
- **Owner.** `Tensor` is a plain object holding `shared MlTensorOwner`, a `nocopy` object whose `drop` releases the native handle. The handle is reference counted in the bridge as well, so a bridge-side retain (for a future hook or data-loader worker) needs no Iron change. `Ml.live_tensors()` exposes the bridge's count for tests.
- **Host data.** `from_floats` copies `[Float]` into a `Float64` tensor and `to_list` copies back to a new `[Float]`; no zero-copy path yet. Other element types arrive with the generated bindings.
- **ABI.** One header, `src/stdlib/iron_ml_abi.h`, with `IRON_ML_ABI_VERSION 1`, opaque handles, `int64_t`/`double`/`int32_t` scalars and pointer/length buffers. Status codes follow LibTorch's exception classes plus `ARGUMENT`, `BACKEND` and `DEVICE` raised by the bridge itself. The shim checks the bridge's ABI before the first tensor.
- **Packages.** `src/ml/libtorch.pin` lists `host flavor version url sha256`; `build_backend.sh` builds one package per flavor into `~/.iron/ml/libtorch-<version>-<flavor>-abi<N>`. `IRON_ML_BACKEND` names a flavor or a directory; otherwise the first installed flavor in pin order (CPU first) is used. The executable links the bridge by absolute path with an rpath to the package, and the bridge finds LibTorch through `$ORIGIN`; this keeps `iron run` and copied binaries working without copying 1-3 GB of LibTorch next to each executable. Relocatable bundles are a later packaging step.
- **CUDA.** LibTorch 2.15.0 is published for CUDA only as `cu132`, which runs on driver 580 (CUDA 13.0) through CUDA minor-version compatibility; this was verified on an RTX 4080. The bridge decides CUDA availability itself and returns `DEVICE` for a CPU package, a missing GPU or a bad index, so `MlDevice.cuda(i)` never aborts.
- **Not yet.** Native bundles, cross targets, Windows and the web refuse `import ml` with a diagnostic. Libraries with a transitive ml dependency are not tested yet.
