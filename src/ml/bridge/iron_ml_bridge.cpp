// iron_ml_bridge.cpp -- the LibTorch side of the ml backend.
//
// Implements the C ABI in stdlib/iron_ml_abi.h. Every fallible entry point
// runs its body through `guarded`, which turns any C++ exception into a
// status and an owned message, so nothing unwinds into the C caller.
// Results are written to the output slot only after the operation has
// fully succeeded; a handle allocated on the way is owned by a unique_ptr
// until then, so a failure releases it.

#define IRON_ML_BRIDGE_BUILD 1
#include "iron_ml_abi.h"

#include <torch/torch.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <string>

#if defined(__linux__) || defined(__APPLE__)
#include <dlfcn.h>
#endif

#ifndef IRON_ML_BACKEND_VERSION
#define IRON_ML_BACKEND_VERSION "unknown"
#endif
#ifndef IRON_ML_BACKEND_KIND
#define IRON_ML_BACKEND_KIND "cpu"
#endif

struct IronMlTensor {
    std::atomic<int64_t> refs{1};
    at::Tensor tensor;
    explicit IronMlTensor(at::Tensor t) : tensor(std::move(t)) {}
};

namespace {

std::atomic<int64_t> g_live{0};

IronMlTensor *new_handle(at::Tensor t) {
    IronMlTensor *h = new IronMlTensor(std::move(t));
    g_live.fetch_add(1, std::memory_order_relaxed);
    return h;
}

void delete_handle(IronMlTensor *h) {
    delete h;
    g_live.fetch_sub(1, std::memory_order_relaxed);
}

struct HandleDeleter {
    void operator()(IronMlTensor *h) const { delete_handle(h); }
};
using OwnedHandle = std::unique_ptr<IronMlTensor, HandleDeleter>;

char *copy_message(const std::string &s) {
    char *m = static_cast<char *>(std::malloc(s.size() + 1));
    if (!m) return nullptr;
    std::memcpy(m, s.data(), s.size());
    m[s.size()] = '\0';
    return m;
}

// c10::Error carries the upstream message and, with
// TORCH_SHOW_CPP_STACKTRACES, a backtrace; only the message crosses.
IronMlStatus fail(char **message, IronMlStatus code, const std::string &text) {
    if (message) *message = copy_message(text);
    return code;
}

template <typename F>
IronMlStatus guarded(char **message, F &&body) {
    if (message) *message = nullptr;
    try {
        body();
        return IRON_ML_OK;
    } catch (const c10::IndexError &e) {
        return fail(message, IRON_ML_ERR_INDEX, e.what_without_backtrace());
    } catch (const c10::ValueError &e) {
        return fail(message, IRON_ML_ERR_VALUE, e.what_without_backtrace());
    } catch (const c10::TypeError &e) {
        return fail(message, IRON_ML_ERR_TYPE, e.what_without_backtrace());
    } catch (const c10::NotImplementedError &e) {
        return fail(message, IRON_ML_ERR_NOT_IMPLEMENTED, e.what_without_backtrace());
    } catch (const c10::OutOfMemoryError &e) {
        return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, e.what_without_backtrace());
    } catch (const c10::Error &e) {
        return fail(message, IRON_ML_ERR_TORCH, e.what_without_backtrace());
    } catch (const std::bad_alloc &) {
        return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception &e) {
        return fail(message, IRON_ML_ERR_BACKEND, e.what());
    } catch (...) {
        return fail(message, IRON_ML_ERR_BACKEND, "unknown exception in the ml backend");
    }
}

struct ArgumentError {
    std::string text;
};

struct DeviceError {
    std::string text;
};

// The bridge's own checks fail as IRON_ML_ERR_ARGUMENT or
// IRON_ML_ERR_DEVICE.
template <typename F>
IronMlStatus checked(char **message, F &&body) {
    std::string own_error;
    IronMlStatus own_code = IRON_ML_OK;
    IronMlStatus st = guarded(message, [&] {
        try {
            body();
        } catch (const ArgumentError &e) {
            own_error = e.text;
            own_code = IRON_ML_ERR_ARGUMENT;
        } catch (const DeviceError &e) {
            own_error = e.text;
            own_code = IRON_ML_ERR_DEVICE;
        }
    });
    if (st == IRON_ML_OK && own_code != IRON_ML_OK) return fail(message, own_code, own_error);
    return st;
}

// The LibTorch device for an ABI device, checked before any work is
// queued on it: a CUDA request without CUDA, or for an index past the
// last device, is a recoverable error rather than a CUDA failure later.
c10::Device device_of(int32_t type, int64_t index) {
    if (type == IRON_ML_DEVICE_CPU) {
        if (index != -1 && index != 0)
            throw DeviceError{"the CPU device has no index " + std::to_string(index)};
        return c10::Device(c10::kCPU);
    }
    if (type == IRON_ML_DEVICE_CUDA) {
        if (std::string(IRON_ML_BACKEND_KIND) != "cuda")
            throw DeviceError{"CUDA is not available: this ml backend is the CPU build of LibTorch "
                              IRON_ML_BACKEND_VERSION};
        if (!torch::cuda::is_available())
            throw DeviceError{"CUDA is not available: LibTorch found no CUDA driver or device"};
        int64_t n = static_cast<int64_t>(torch::cuda::device_count());
        if (index < 0 || index >= n)
            throw DeviceError{"CUDA device " + std::to_string(index) + " does not exist (" +
                              std::to_string(n) + (n == 1 ? " device)" : " devices)")};
        return c10::Device(c10::kCUDA, static_cast<c10::DeviceIndex>(index));
    }
    throw ArgumentError{"unknown device type " + std::to_string(type)};
}

c10::ScalarType dtype_of(int32_t dtype) {
    if (dtype == IRON_ML_DTYPE_FLOAT32) return torch::kFloat32;
    if (dtype == IRON_ML_DTYPE_FLOAT64) return torch::kFloat64;
    throw ArgumentError{"unknown element type " + std::to_string(dtype)};
}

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

template <typename F>
IronMlStatus produce(IronMlTensor **out, char **message, F &&make) {
    if (out) *out = nullptr;
    OwnedHandle made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        made.reset(new_handle(make()));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

int64_t write_dims(c10::IntArrayRef dims, int64_t *out, int64_t cap) {
    int64_t n = static_cast<int64_t>(dims.size());
    for (int64_t i = 0; out && i < n && i < cap; i++) out[i] = dims[static_cast<size_t>(i)];
    return n;
}

}  // namespace

extern "C" {

int32_t iron_ml_abi_version(void) { return IRON_ML_ABI_VERSION; }

const char *iron_ml_backend_version(void) { return IRON_ML_BACKEND_VERSION; }

int64_t iron_ml_live_tensors(void) { return g_live.load(std::memory_order_relaxed); }

void iron_ml_string_free(char *message) { std::free(message); }

const char *iron_ml_backend_kind(void) { return IRON_ML_BACKEND_KIND; }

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

IronMlStatus iron_ml_synchronize(int32_t device_type, int64_t device_index, char **message) {
    return checked(message, [&] {
        c10::Device d = device_of(device_type, device_index);
        if (d.is_cuda()) torch::cuda::synchronize(d.index());
    });
}

void iron_ml_manual_seed(uint64_t seed) {
    try {
        torch::manual_seed(seed);
    } catch (...) {
    }
}

IronMlStatus iron_ml_rand(const int64_t *sizes, int64_t ndim, int32_t dtype,
                          int32_t device_type, int64_t device_index,
                          IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        c10::Device device = device_of(device_type, device_index);
        return torch::rand(dims_of(sizes, ndim),
                           torch::TensorOptions().dtype(dtype_of(dtype)).device(device));
    });
}

void iron_ml_tensor_retain(IronMlTensor *t) {
    if (t) t->refs.fetch_add(1, std::memory_order_relaxed);
}

void iron_ml_tensor_release(IronMlTensor *t) {
    if (t && t->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete_handle(t);
}

IronMlStatus iron_ml_tensor_from_f64(const double *values, int64_t count,
                                     const int64_t *sizes, int64_t ndim,
                                     int32_t device_type, int64_t device_index,
                                     IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        c10::Device device = device_of(device_type, device_index);
        c10::IntArrayRef dims = dims_of(sizes, ndim);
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
        at::Tensor t = torch::empty(dims, torch::TensorOptions().dtype(torch::kFloat64).device(torch::kCPU));
        if (count > 0) std::memcpy(t.data_ptr<double>(), values, static_cast<size_t>(count) * sizeof(double));
        return device.is_cpu() ? t : t.to(device);
    });
}

int64_t iron_ml_tensor_dim(const IronMlTensor *t) { return t ? t->tensor.dim() : 0; }

int64_t iron_ml_tensor_numel(const IronMlTensor *t) { return t ? t->tensor.numel() : 0; }

int64_t iron_ml_tensor_sizes(const IronMlTensor *t, int64_t *out, int64_t cap) {
    return t ? write_dims(t->tensor.sizes(), out, cap) : 0;
}

int64_t iron_ml_tensor_strides(const IronMlTensor *t, int64_t *out, int64_t cap) {
    return t ? write_dims(t->tensor.strides(), out, cap) : 0;
}

int64_t iron_ml_tensor_storage_offset(const IronMlTensor *t) {
    return t ? t->tensor.storage_offset() : 0;
}

int32_t iron_ml_tensor_is_contiguous(const IronMlTensor *t) {
    return t && t->tensor.is_contiguous() ? 1 : 0;
}

int32_t iron_ml_tensor_is_alias_of(const IronMlTensor *a, const IronMlTensor *b) {
    return a && b && a->tensor.is_alias_of(b->tensor) ? 1 : 0;
}

int32_t iron_ml_tensor_requires_grad(const IronMlTensor *t) {
    return t && t->tensor.requires_grad() ? 1 : 0;
}

int32_t iron_ml_tensor_device_type(const IronMlTensor *t) {
    return t && t->tensor.device().is_cuda() ? IRON_ML_DEVICE_CUDA : IRON_ML_DEVICE_CPU;
}

int32_t iron_ml_tensor_dtype(const IronMlTensor *t) {
    if (!t) return IRON_ML_DTYPE_OTHER;
    switch (t->tensor.scalar_type()) {
        case torch::kFloat32: return IRON_ML_DTYPE_FLOAT32;
        case torch::kFloat64: return IRON_ML_DTYPE_FLOAT64;
        default: return IRON_ML_DTYPE_OTHER;
    }
}

int64_t iron_ml_tensor_device_index(const IronMlTensor *t) {
    return t ? static_cast<int64_t>(t->tensor.device().index()) : -1;
}

const char *iron_ml_tensor_dtype_name(const IronMlTensor *t) {
    return t ? c10::toString(t->tensor.scalar_type()) : "";
}

IronMlStatus iron_ml_tensor_item_f64(const IronMlTensor *t, double *out, char **message) {
    double value = 0.0;
    IronMlStatus st = checked(message, [&] {
        require_handle(t, "the receiver");
        value = t->tensor.item<double>();
    });
    if (st == IRON_ML_OK && out) *out = value;
    return st;
}

IronMlStatus iron_ml_tensor_copy_f64(const IronMlTensor *t, double *out, int64_t count,
                                     char **message) {
    return checked(message, [&] {
        require_handle(t, "the receiver");
        if (count != t->tensor.numel())
            throw ArgumentError{"buffer holds " + std::to_string(count) + " values, tensor has " +
                                std::to_string(t->tensor.numel())};
        if (count == 0) return;
        if (!out) throw ArgumentError{"no output buffer"};
        at::Tensor c = t->tensor.detach().to(torch::kCPU, torch::kFloat64).contiguous();
        std::memcpy(out, c.data_ptr<double>(), static_cast<size_t>(count) * sizeof(double));
    });
}

IronMlStatus iron_ml_tensor_set_requires_grad(IronMlTensor *t, int32_t flag, char **message) {
    return checked(message, [&] {
        require_handle(t, "the receiver");
        t->tensor.requires_grad_(flag != 0);
    });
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
        const at::Tensor &g = t->tensor.grad();
        if (g.defined()) made.reset(new_handle(g));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_mul_tensor(const IronMlTensor *a, const IronMlTensor *b,
                                IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        require_handle(b, "the argument");
        return a->tensor.mul(b->tensor);
    });
}

IronMlStatus iron_ml_mul_scalar(const IronMlTensor *a, double b, IronMlTensor **out,
                                char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.mul(b);
    });
}

IronMlStatus iron_ml_add_tensor(const IronMlTensor *a, const IronMlTensor *b,
                                IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        require_handle(b, "the argument");
        return a->tensor.add(b->tensor);
    });
}

IronMlStatus iron_ml_add_scalar(const IronMlTensor *a, double b, IronMlTensor **out,
                                char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.add(b);
    });
}

IronMlStatus iron_ml_matmul(const IronMlTensor *a, const IronMlTensor *b, IronMlTensor **out,
                            char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        require_handle(b, "the argument");
        return a->tensor.matmul(b->tensor);
    });
}

IronMlStatus iron_ml_pow_scalar(const IronMlTensor *a, double exponent, IronMlTensor **out,
                                char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.pow(exponent);
    });
}

IronMlStatus iron_ml_square(const IronMlTensor *a, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.square();
    });
}

IronMlStatus iron_ml_sum(const IronMlTensor *a, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.sum();
    });
}

IronMlStatus iron_ml_transpose(const IronMlTensor *a, int64_t dim0, int64_t dim1,
                               IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.transpose(dim0, dim1);
    });
}

IronMlStatus iron_ml_clone(const IronMlTensor *a, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.clone();
    });
}

IronMlStatus iron_ml_detach(const IronMlTensor *a, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.detach();
    });
}

IronMlStatus iron_ml_sub_tensor(const IronMlTensor *a, const IronMlTensor *b,
                                IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        require_handle(b, "the argument");
        return a->tensor.sub(b->tensor);
    });
}

IronMlStatus iron_ml_abs(const IronMlTensor *a, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.abs();
    });
}

IronMlStatus iron_ml_max(const IronMlTensor *a, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.max();
    });
}

IronMlStatus iron_ml_mean(const IronMlTensor *a, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.mean();
    });
}

IronMlStatus iron_ml_to_device(const IronMlTensor *a, int32_t device_type, int64_t device_index,
                               IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.to(device_of(device_type, device_index));
    });
}

IronMlStatus iron_ml_to_dtype(const IronMlTensor *a, int32_t dtype, IronMlTensor **out,
                              char **message) {
    return produce(out, message, [&] {
        require_handle(a, "the receiver");
        return a->tensor.to(dtype_of(dtype));
    });
}

IronMlStatus iron_ml_allclose(const IronMlTensor *a, const IronMlTensor *b, double rtol,
                              double atol, int32_t *out, char **message) {
    bool same = false;
    IronMlStatus st = checked(message, [&] {
        require_handle(a, "the receiver");
        require_handle(b, "the argument");
        same = a->tensor.allclose(b->tensor, rtol, atol);
    });
    if (st == IRON_ML_OK && out) *out = same ? 1 : 0;
    return st;
}

}  // extern "C"
