// iron_ml_bridge.cpp -- the hand-written half of the ml backend bridge.
//
// Implements the C ABI in stdlib/iron_ml_abi.h except the generated
// operator entries (iron_ml_ops.cpp). The guard, the handle types and the
// argument conversions both halves use are in iron_ml_bridge_internal.h.

#include "iron_ml_bridge_internal.h"

#include <mutex>

#if defined(__linux__) || defined(__APPLE__)
#include <dlfcn.h>
#include <unistd.h>
#endif
#if defined(__linux__) && defined(IRON_ML_CUDA_BUILD)
#include <ATen/native/transformers/attention.h>
#include <ATen/native/transformers/cuda/sdp_utils.h>
#include <ATen/native/transformers/sdp_utils_cpp.h>
#endif

namespace iron_ml {

std::atomic<int64_t> g_live{0};

namespace {

c10::IntArrayRef dims_of(const int64_t *sizes, int64_t ndim) {
    if (ndim < 0 || ndim > 64) throw ArgumentError{"a tensor has 0 to 64 dimensions"};
    if (ndim > 0 && !sizes) throw ArgumentError{"no sizes given"};
    for (int64_t i = 0; i < ndim; i++)
        if (sizes[i] < 0)
            throw ArgumentError{"size " + std::to_string(sizes[i]) + " of dimension " +
                                std::to_string(i) + " is negative"};
    return c10::IntArrayRef(sizes, static_cast<size_t>(ndim));
}

void require_handle(const IronMlTensor *t, const char *what) {
    if (!t) throw ArgumentError{std::string(what) + " is not a tensor"};
}

int64_t write_dims(c10::IntArrayRef dims, int64_t *out, int64_t cap) {
    int64_t n = static_cast<int64_t>(dims.size());
    for (int64_t i = 0; out && i < n && i < cap; i++) out[i] = dims[static_cast<size_t>(i)];
    return n;
}

// The host element types: the C type the ABI reads and writes for each.
c10::ScalarType host_type_of(int32_t code, size_t *width) {
    switch (code) {
        case IRON_ML_DTYPE_FLOAT64: *width = sizeof(double); return at::kDouble;
        case IRON_ML_DTYPE_FLOAT32: *width = sizeof(float); return at::kFloat;
        case IRON_ML_DTYPE_INT64: *width = sizeof(int64_t); return at::kLong;
        case IRON_ML_DTYPE_BOOL: *width = sizeof(bool); return at::kBool;
        default:
            throw ArgumentError{"host data is Float64, Float32, Int64 or Bool, not element type " +
                                std::to_string(code)};
    }
}

bool defined(const IronMlTensor *t) { return t && t->tensor.defined(); }

#if defined(__linux__)
// LibTorch's CUDA archives ship libcudnn.so.9, the front of cuDNN, without
// the libraries it loads on first use (libcudnn_graph.so.9 and the
// engines, which PyTorch gets from the nvidia-cudnn wheel). Without them
// the first cuDNN call, a convolution or scaled dot-product attention on a
// GPU for example, aborts the process. The CUDA package installs them from
// NVIDIA's wheel beside the front (src/cli/ml_backend.c). When the front is
// loaded but they cannot be found (a package installed without them, or
// with some removed), cuDNN is turned off: the operators that ask
// LibTorch's switch use LibTorch's own CUDA kernels instead, and those
// that call cuDNN directly fail (require_cudnn).
#if defined(IRON_ML_CUDA_BUILD)
// Scaled dot-product attention on CUDA picks its kernel in
// sdp::select_sdp_backend, which asks cuDNN for its version before it
// looks at any switch, so it aborts even with every cuDNN switch off. With
// cuDNN missing the choice is made here instead, in LibTorch's own order
// without cuDNN: flash attention, then memory-efficient attention, then
// the math kernel, each only when its switch is on and it accepts the
// inputs.
int64_t sdp_choice_without_cudnn(const at::Tensor &query, const at::Tensor &key, const at::Tensor &value,
                                 const std::optional<at::Tensor> &attn_mask, double dropout_p, bool is_causal,
                                 std::optional<double> /*scale*/, bool enable_gqa) {
    auto &ctx = at::globalContext();
    sdp::sdp_params params{query, key, value, attn_mask, dropout_p, is_causal, enable_gqa};
    params = sdp::normalize_unbatched_input(params);
    if (ctx.userEnabledFlashSDP() && sdp::can_use_flash_attention(params, false))
        return static_cast<int64_t>(sdp::SDPBackend::flash_attention);
    if (ctx.userEnabledMemEfficientSDP() && sdp::can_use_mem_efficient_attention(params, false))
        return static_cast<int64_t>(sdp::SDPBackend::efficient_attention);
    TORCH_CHECK(ctx.userEnabledMathSDP(),
                "no scaled dot-product attention kernel is enabled for these inputs (cuDNN is not installed)");
    return static_cast<int64_t>(sdp::SDPBackend::math);
}
#endif

// The libraries cuDNN 9's front loads by name, from its own directory or
// the loader's path, at the first call that needs each (the cuDNN
// 9.26.0.51 the CUDA package installs, #2811). The first is looked up as
// the front would; the others must lie beside it.
const char *const k_cudnn_parts[] = {
    "libcudnn_graph.so.9",          "libcudnn_ops.so.9",
    "libcudnn_cnn.so.9",            "libcudnn_adv.so.9",
    "libcudnn_ext.so.9",            "libcudnn_heuristic.so.9",
    "libcudnn_engines_precompiled.so.9",
    "libcudnn_engines_runtime_compiled.so.9",
    "libcudnn_engines_tensor_ir.so.9",
};

// Empty when cuDNN is complete or not part of the package (the CPU
// package); otherwise the library found missing, and cuDNN is off.
std::string g_cudnn_missing;

struct CudnnCheck {
    CudnnCheck() {
        void *front = dlopen("libcudnn.so.9", RTLD_LAZY | RTLD_NOLOAD);
        if (!front) return;
        void *graph = dlopen(k_cudnn_parts[0], RTLD_LAZY);
        if (!graph) {
            g_cudnn_missing = k_cudnn_parts[0];
        } else {
            char dir[4096] = {0};
            if (dlinfo(graph, RTLD_DI_ORIGIN, dir) == 0) {
                for (const char *part : k_cudnn_parts) {
                    std::string path = std::string(dir) + "/" + part;
                    if (access(path.c_str(), R_OK) != 0) {
                        g_cudnn_missing = part;
                        break;
                    }
                }
            }
            // Left loaded: the front loads it at its first call anyway, and
            // unloading it would drop what its constructors allocated
            // (LeakSanitizer reports that as a leak in an unknown module).
        }
        if (!g_cudnn_missing.empty()) {
            at::globalContext().setUserEnabledCuDNN(false);
            // Scaled dot-product attention has its own cuDNN switch.
            at::globalContext().setSDPUseCuDNN(false);
#if defined(IRON_ML_CUDA_BUILD)
            at::native::_fused_sdp_choice_stub.set_cuda_dispatch_ptr(&sdp_choice_without_cudnn);
#endif
        }
        dlclose(front);
    }
} g_cudnn_check;
#endif

// The labels of CTC targets against the classes of log_probs; counts[r]
// is the target length of row r (n rows).
void check_ctc_counts(const char *what, const at::Tensor &log_probs, const at::Tensor &targets,
                      const int64_t *counts, int64_t n) {
    if (log_probs.dim() < 1 || !at::isIntegralType(targets.scalar_type(), false) ||
        (targets.dim() != 1 && targets.dim() != 2))
        return;
    int64_t classes = log_probs.size(-1);
    at::Tensor t = targets.detach().to(at::kCPU, at::kLong).contiguous();
    const int64_t *labels = t.data_ptr<int64_t>();
    // The first `want` of the `have` labels at row.
    auto check = [&](const int64_t *row, int64_t have, int64_t want) {
        for (int64_t k = 0; k < std::min(have, std::max<int64_t>(want, 0)); k++)
            if (row[k] < 0 || row[k] >= classes)
                throw ArgumentError{std::string(what) + "the target label " + std::to_string(row[k]) +
                                    " is outside [0, " + std::to_string(classes) + ")"};
    };
    if (t.dim() == 2) {
        // A row per batch element, padded to the longest target.
        for (int64_t r = 0; r < std::min<int64_t>(t.size(0), n); r++)
            check(labels + r * t.size(1), t.size(1), counts[r]);
    } else {
        // The targets of the batch one after the other.
        int64_t at_label = 0;
        for (int64_t r = 0; r < n && at_label < t.numel(); r++) {
            check(labels + at_label, t.numel() - at_label, counts[r]);
            at_label += std::max<int64_t>(counts[r], 0);
        }
    }
}

}  // namespace

void check_ctc_labels(const char *what, const at::Tensor &log_probs, const at::Tensor &targets,
                      const at::Tensor &target_lengths) {
    if (!at::isIntegralType(target_lengths.scalar_type(), false)) return;
    at::Tensor n = target_lengths.detach().to(at::kCPU, at::kLong).reshape({-1}).contiguous();
    check_ctc_counts(what, log_probs, targets, n.data_ptr<int64_t>(), n.numel());
}

void check_ctc_labels(const char *what, const at::Tensor &log_probs, const at::Tensor &targets,
                      c10::IntArrayRef target_lengths) {
    check_ctc_counts(what, log_probs, targets, target_lengths.data(),
                     static_cast<int64_t>(target_lengths.size()));
}

void require_cudnn(const char *op) {
#if defined(__linux__)
    if (!g_cudnn_missing.empty())
        throw DeviceError{std::string(op) + " runs on cuDNN, which is not installed: " + g_cudnn_missing +
                          " is missing beside libcudnn.so.9; reinstall the CUDA package with "
                          "`iron ml install --force`, which installs cuDNN with it"};
#else
    (void)op;
#endif
}

}  // namespace iron_ml

using namespace iron_ml;

extern "C" {

int32_t iron_ml_abi_version(void) { return IRON_ML_ABI_VERSION; }

const char *iron_ml_backend_version(void) { return IRON_ML_BACKEND_VERSION; }

int64_t iron_ml_live_tensors(void) { return g_live.load(std::memory_order_relaxed); }

void iron_ml_string_free(char *message) { std::free(message); }

const char *iron_ml_backend_kind(void) { return IRON_ML_BACKEND_KIND; }

const char *iron_ml_ops_digest(void) { return IRON_ML_OPS_DIGEST; }

int32_t iron_ml_cuda_is_available(void) {
    try {
        return std::string(IRON_ML_BACKEND_KIND) == "cuda" && torch::cuda::is_available() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

int64_t iron_ml_cuda_device_count(void) {
    try {
        return iron_ml_cuda_is_available() ? static_cast<int64_t>(torch::cuda::device_count()) : 0;
    } catch (...) {
        return 0;
    }
}

IronMlStatus iron_ml_cuda_device_name(int64_t index, char **name, char **message) {
    if (name) *name = nullptr;
    std::string found;
    IronMlStatus st = checked(message, [&] {
        device_of(IRON_ML_DEVICE_CUDA, index);
        // LibTorch's device properties need the CUDA headers; the driver
        // API's cuDeviceGetName needs none, and the driver is loaded already.
#if defined(__linux__)
        void *lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) throw DeviceError{"the CUDA driver library libcuda.so.1 cannot be loaded"};
        using init_fn = int (*)(unsigned);
        using get_fn = int (*)(int *, int);
        using name_fn = int (*)(char *, int, int);
        auto cu_init = reinterpret_cast<init_fn>(dlsym(lib, "cuInit"));
        auto cu_get = reinterpret_cast<get_fn>(dlsym(lib, "cuDeviceGet"));
        auto cu_name = reinterpret_cast<name_fn>(dlsym(lib, "cuDeviceGetName"));
        int dev = 0;
        char buf[256] = {0};
        if (!cu_init || !cu_get || !cu_name || cu_init(0) != 0 ||
            cu_get(&dev, static_cast<int>(index)) != 0 || cu_name(buf, sizeof(buf), dev) != 0) {
            dlclose(lib);
            throw DeviceError{"the CUDA driver did not name device " + std::to_string(index)};
        }
        dlclose(lib);
        found = buf;
#else
        throw DeviceError{"device names need the CUDA driver API (Linux only)"};
#endif
    });
    if (st == IRON_ML_OK && name) *name = copy_message(found);
    return st;
}

namespace {

// The caching allocator of CUDA devices, reached through the allocator
// interface every accelerator shares (c10/core/CachingDeviceAllocator.h):
// c10/cuda/CUDACachingAllocator.h needs the CUDA toolkit's headers, which
// the bridge is built without. Called after device_of has accepted a CUDA
// device, so libtorch_cuda is loaded and has registered it.
//
// The allocator gets its per-device tables in LibTorch's lazy initialization
// of CUDA, which the first CUDA tensor of the process runs, on whichever
// thread makes it. DeviceAllocator::initialized() reads those tables without
// a lock, so asking it here would race with a first tensor made on another
// thread. Running the same initialization (once per process, under
// LibTorch's own once flag) is the synchronized way to find the tables
// complete: it counts the devices and builds the tables, and creates no
// CUDA context and allocates nothing on a device.
c10::DeviceAllocator *cuda_allocator() {
    auto *a = dynamic_cast<c10::DeviceAllocator *>(c10::GetAllocator(c10::DeviceType::CUDA));
    if (!a) throw DeviceError{"LibTorch has no caching allocator for CUDA devices"};
    at::globalContext().lazyInitDevice(c10::DeviceType::CUDA);
    return a;
}

c10::Device cuda_device_of(int32_t device_type, int64_t device_index) {
    if (device_type != IRON_ML_DEVICE_CUDA)
        throw ArgumentError{"the memory of the CPU device is not counted: give a CUDA device"};
    return device_of(device_type, device_index);
}

}  // namespace

IronMlStatus iron_ml_cuda_memory_stat(int32_t device_type, int64_t device_index, int32_t stat,
                                      int64_t *bytes, char **message) {
    if (bytes) *bytes = 0;
    return checked(message, [&] {
        if (stat < IRON_ML_CUDA_MEMORY_ALLOCATED || stat > IRON_ML_CUDA_MEMORY_MAX_RESERVED)
            throw ArgumentError{"unknown memory statistic " + std::to_string(stat)};
        c10::Device d = cuda_device_of(device_type, device_index);
        c10::DeviceAllocator *a = cuda_allocator();
        auto stats = a->getDeviceStats(d.index());
        const auto all = static_cast<size_t>(c10::CachingAllocator::StatType::AGGREGATE);
        const c10::CachingAllocator::Stat &s =
            stat == IRON_ML_CUDA_MEMORY_ALLOCATED || stat == IRON_ML_CUDA_MEMORY_MAX_ALLOCATED
                ? stats.allocated_bytes[all]
                : stats.reserved_bytes[all];
        int64_t v = stat == IRON_ML_CUDA_MEMORY_ALLOCATED || stat == IRON_ML_CUDA_MEMORY_RESERVED
                        ? s.current
                        : s.peak;
        if (bytes) *bytes = v;
    });
}

IronMlStatus iron_ml_cuda_reset_peak_memory_stats(int32_t device_type, int64_t device_index,
                                                  char **message) {
    return checked(message, [&] {
        c10::Device d = cuda_device_of(device_type, device_index);
        c10::DeviceAllocator *a = cuda_allocator();
        a->resetPeakStats(d.index());
    });
}

IronMlStatus iron_ml_cuda_empty_cache(char **message) {
    return checked(message, [&] {
        // Any device will do: the check is for a CUDA backend with a device.
        device_of(IRON_ML_DEVICE_CUDA, 0);
        c10::DeviceAllocator *a = cuda_allocator();
        a->emptyCache();
    });
}

IronMlStatus iron_ml_synchronize(int32_t device_type, int64_t device_index, char **message) {
    return checked(message, [&] {
        c10::Device d = device_of(device_type, device_index);
        if (d.is_cuda()) torch::cuda::synchronize(d.index());
    });
}

IronMlStatus iron_ml_manual_seed(uint64_t seed, char **message) {
    return checked(message, [&] { torch::manual_seed(seed); });
}

void iron_ml_tensor_retain(IronMlTensor *t) {
    if (t) t->refs.fetch_add(1, std::memory_order_relaxed);
}

void iron_ml_tensor_release(IronMlTensor *t) {
    if (t && t->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete_handle(t);
}

void iron_ml_handles_free(IronMlTensor **items) { std::free(items); }

IronMlStatus iron_ml_generator_new(int32_t device_type, int64_t device_index, uint64_t seed,
                                   IronMlGenerator **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlGenerator> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        c10::Device device = device_of(device_type, device_index);
        at::Generator g = at::globalContext().defaultGenerator(device).clone();
        {
            std::lock_guard<std::mutex> lock(g.mutex());
            g.set_current_seed(seed);
        }
        made.reset(new IronMlGenerator(std::move(g)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_generator_release(IronMlGenerator *g) {
    if (g && g->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete g;
}

uint64_t iron_ml_generator_seed(const IronMlGenerator *g) {
    if (!g) return 0;
    try {
        std::lock_guard<std::mutex> lock(const_cast<IronMlGenerator *>(g)->generator.mutex());
        return g->generator.current_seed();
    } catch (...) {
        return 0;
    }
}

IronMlStatus iron_ml_tensor_from_data(const void *values, int64_t count, int32_t host_type,
                                      const int64_t *sizes, int64_t ndim, int32_t device_type,
                                      int64_t device_index, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        c10::Device device = device_of(device_type, device_index);
        c10::IntArrayRef dims = dims_of(sizes, ndim);
        size_t width = 0;
        c10::ScalarType type = host_type_of(host_type, &width);
        if (count < 0 || (count > 0 && !values)) throw ArgumentError{"no values given"};
        int64_t total = 1;
        for (int64_t i = 0; i < ndim; i++) {
            if (sizes[i] != 0 && total > INT64_MAX / sizes[i])
                throw ArgumentError{"the sizes overflow the element count"};
            total *= sizes[i];
        }
        if (total != count)
            throw ArgumentError{"sizes hold " + std::to_string(total) + " elements but " +
                                std::to_string(count) + " values were given"};
        at::Tensor t = torch::empty(dims, torch::TensorOptions().dtype(type).device(torch::kCPU));
        if (count > 0) std::memcpy(t.data_ptr(), values, static_cast<size_t>(count) * width);
        return device.is_cpu() ? t : t.to(device);
    });
}

int32_t iron_ml_tensor_defined(const IronMlTensor *t) { return defined(t) ? 1 : 0; }

int64_t iron_ml_tensor_dim(const IronMlTensor *t) { return defined(t) ? t->tensor.dim() : 0; }

int64_t iron_ml_tensor_numel(const IronMlTensor *t) { return defined(t) ? t->tensor.numel() : 0; }

int64_t iron_ml_tensor_sizes(const IronMlTensor *t, int64_t *out, int64_t cap) {
    return defined(t) ? write_dims(t->tensor.sizes(), out, cap) : 0;
}

int64_t iron_ml_tensor_strides(const IronMlTensor *t, int64_t *out, int64_t cap) {
    // A sparse or nested tensor has no strides; report none.
    if (!defined(t) || t->tensor.layout() != at::kStrided || t->tensor.is_nested()) return 0;
    return write_dims(t->tensor.strides(), out, cap);
}

int64_t iron_ml_tensor_storage_offset(const IronMlTensor *t) {
    if (!defined(t) || t->tensor.layout() != at::kStrided || t->tensor.is_nested()) return 0;
    return t->tensor.storage_offset();
}

int32_t iron_ml_tensor_is_contiguous(const IronMlTensor *t) {
    if (!defined(t) || t->tensor.layout() != at::kStrided || t->tensor.is_nested()) return 0;
    return t->tensor.is_contiguous() ? 1 : 0;
}

int32_t iron_ml_tensor_is_alias_of(const IronMlTensor *a, const IronMlTensor *b) {
    if (!defined(a) || !defined(b)) return 0;
    try {
        return a->tensor.is_alias_of(b->tensor) ? 1 : 0;
    } catch (...) {
        return 0;  // a tensor without storage (sparse) aliases nothing
    }
}

int32_t iron_ml_tensor_requires_grad(const IronMlTensor *t) {
    return defined(t) && t->tensor.requires_grad() ? 1 : 0;
}

int32_t iron_ml_tensor_device_type(const IronMlTensor *t) {
    return defined(t) && t->tensor.device().is_cuda() ? IRON_ML_DEVICE_CUDA : IRON_ML_DEVICE_CPU;
}

int32_t iron_ml_tensor_dtype(const IronMlTensor *t) {
    return defined(t) ? dtype_code(t->tensor.scalar_type()) : IRON_ML_DTYPE_OTHER;
}

int64_t iron_ml_tensor_device_index(const IronMlTensor *t) {
    return defined(t) ? static_cast<int64_t>(t->tensor.device().index()) : -1;
}

const char *iron_ml_tensor_dtype_name(const IronMlTensor *t) {
    return defined(t) ? c10::toString(t->tensor.scalar_type()) : "Undefined";
}

IronMlStatus iron_ml_tensor_copy_data(const IronMlTensor *t, int32_t host_type, void *out,
                                      int64_t count, char **message) {
    return checked(message, [&] {
        require_handle(t, "the receiver");
        if (!t->tensor.defined()) throw ArgumentError{"the tensor is undefined"};
        size_t width = 0;
        c10::ScalarType type = host_type_of(host_type, &width);
        if (count != t->tensor.numel())
            throw ArgumentError{"buffer holds " + std::to_string(count) + " values, tensor has " +
                                std::to_string(t->tensor.numel())};
        if (count == 0) return;
        if (!out) throw ArgumentError{"no output buffer"};
        at::Tensor c = t->tensor.detach().to(torch::kCPU, type).contiguous();
        std::memcpy(out, c.data_ptr(), static_cast<size_t>(count) * width);
    });
}

IronMlStatus iron_ml_tensor_host_view(const IronMlTensor *t, int32_t host_type,
                                      IronMlTensor **view, int64_t *data, int32_t *copied,
                                      char **message) {
    if (view) *view = nullptr;
    OwnedHandle made;
    int64_t address = 0;
    bool was_copied = false;
    IronMlStatus st = checked(message, [&] {
        require_handle(t, "the receiver");
        if (!view || !data || !copied) throw ArgumentError{"no output slot"};
        if (!t->tensor.defined()) throw ArgumentError{"the tensor is undefined"};
        size_t width = 0;
        c10::ScalarType type = host_type_of(host_type, &width);
        if (!t->tensor.device().is_cpu())
            throw ArgumentError{"host access needs a CPU tensor; this one is on " +
                                t->tensor.device().str() + " (copy it with to(MlDevice.cpu()))"};
        if (t->tensor.layout() != at::kStrided)
            throw ArgumentError{"host access needs a strided tensor"};
        if (t->tensor.scalar_type() != type)
            throw ArgumentError{std::string("the tensor holds ") +
                                c10::toString(t->tensor.scalar_type()) + ", not " +
                                c10::toString(type)};
        at::Tensor v = t->tensor.detach().contiguous();
        was_copied = !v.is_alias_of(t->tensor) || v.data_ptr() != t->tensor.data_ptr();
        address = static_cast<int64_t>(reinterpret_cast<intptr_t>(v.data_ptr()));
        made.reset(new_handle(std::move(v)));
    });
    if (st == IRON_ML_OK) {
        *view = made.release();
        *data = address;
        *copied = was_copied ? 1 : 0;
    }
    return st;
}

IronMlStatus iron_ml_tensor_backward(const IronMlTensor *t, char **message) {
    return checked(message, [&] {
        require_handle(t, "the receiver");
        t->tensor.backward();
    });
}

IronMlStatus iron_ml_tensor_grad(const IronMlTensor *t, IronMlTensor **out, char **message) {
    if (out) *out = nullptr;
    OwnedHandle made;
    IronMlStatus st = checked(message, [&] {
        require_handle(t, "the receiver");
        if (!out) throw ArgumentError{"no output slot"};
        // An undefined tensor has no gradient; LibTorch throws when asked.
        if (!t->tensor.defined()) return;
        const at::Tensor &g = t->tensor.grad();
        if (g.defined()) made.reset(new_handle(g));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_to_device(const IronMlTensor *a, int32_t device_type, int64_t device_index,
                               IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.to(device_of(device_type, device_index));
    });
}

}  // extern "C"
