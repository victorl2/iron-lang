// iron_ml_bridge_internal.h -- what the two halves of the ml bridge share:
// the handle types, the exception guard and the conversions between the C
// ABI (iron_ml_abi.h) and LibTorch's C++ types. iron_ml_bridge.cpp is the
// hand-written half, iron_ml_ops.cpp the generated operator entries.
//
// Every fallible entry point runs its body through `guarded`, which turns
// any C++ exception into a status and an owned message, so nothing unwinds
// into the C caller. Results are written to the output slots only after
// the operation has fully succeeded; handles made on the way are owned by
// unique_ptrs until then, so a failure releases them.

#ifndef IRON_ML_BRIDGE_INTERNAL_H
#define IRON_ML_BRIDGE_INTERNAL_H

#define IRON_ML_BRIDGE_BUILD 1
#include "iron_ml_abi.h"

#include <torch/torch.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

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

struct IronMlGenerator {
    std::atomic<int64_t> refs{1};
    at::Generator generator;
    explicit IronMlGenerator(at::Generator g) : generator(std::move(g)) {}
};

namespace iron_ml {

// Tensor handles alive now (iron_ml_live_tensors).
extern std::atomic<int64_t> g_live;

inline IronMlTensor *new_handle(at::Tensor t) {
    IronMlTensor *h = new IronMlTensor(std::move(t));
    g_live.fetch_add(1, std::memory_order_relaxed);
    return h;
}

inline void delete_handle(IronMlTensor *h) {
    delete h;
    g_live.fetch_sub(1, std::memory_order_relaxed);
}

struct HandleDeleter {
    void operator()(IronMlTensor *h) const { delete_handle(h); }
};
using OwnedHandle = std::unique_ptr<IronMlTensor, HandleDeleter>;

inline char *copy_message(const std::string &s) {
    char *m = static_cast<char *>(std::malloc(s.size() + 1));
    if (!m) return nullptr;
    std::memcpy(m, s.data(), s.size());
    m[s.size()] = '\0';
    return m;
}

// c10::Error carries the upstream message and, with
// TORCH_SHOW_CPP_STACKTRACES, a backtrace; only the message crosses.
inline IronMlStatus fail(char **message, IronMlStatus code, const std::string &text) {
    if (message) *message = copy_message(text);
    return code;
}

// An Iron callback's own error (a hook, a custom function): thrown in the
// trampoline after the callback has returned, carried through LibTorch's
// autograd engine (which keeps any std::exception and rethrows it on the
// thread that called backward), and reported with the callback's status.
struct CallbackError : std::exception {
    IronMlStatus code;
    std::string text;
    CallbackError(IronMlStatus c, std::string t) : code(c), text(std::move(t)) {}
    const char *what() const noexcept override { return text.c_str(); }
};

// LibTorch compiles the CUDA kernel of some operators on the device at
// their first use, through NVRTC (prod, det, lgamma, the special
// functions), and when NVRTC fails it raises the whole source of the
// kernel, 12 to 34 kB, followed by NVRTC's own lines. Only NVRTC's lines
// cross (#2835), and when they name libnvrtc-builtins, which LibTorch's
// archive does not hold and the CUDA package installs beside libnvrtc,
// the message says how to find out whether the package has it, how to
// repair the package, and what a sanitizer build needs (a sanitizer's
// dlopen searches from the program, not from libnvrtc). Any other
// message crosses as it is.
inline std::string without_kernel_source(const char *what) {
    std::string text(what ? what : "");
    size_t at = text.find("\nnvrtc: error: ");
    if (at == std::string::npos) return text;
    std::string log = text.substr(at + 1);
    while (!log.empty() && (log.back() == '\n' || log.back() == ' ')) log.pop_back();
    std::string out = "LibTorch compiles the CUDA kernel of this operator on the device at its first use, "
                      "and NVRTC could not compile it:\n" + log;
    if (log.find("libnvrtc-builtins") != std::string::npos)
        out += "\nThe CUDA package installs that library beside libnvrtc: `iron ml status` says whether it "
               "is there, and `iron ml install --force` reinstalls the package. A program built with a "
               "sanitizer finds it only with the package's libtorch/lib on LD_LIBRARY_PATH";
    return out;
}

// The refusal of a cuDNN operator a TorchScript graph ran with cuDNN missing
// (#2927), taken out of the interpreter's text around it; empty when what is
// another error.
std::string cudnn_refusal_in(const char *what);

template <typename F>
IronMlStatus guarded(char **message, F &&body) {
    if (message) *message = nullptr;
    try {
        body();
        return IRON_ML_OK;
    } catch (const CallbackError &e) {
        return fail(message, e.code, e.text);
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
        std::string refusal = cudnn_refusal_in(e.what_without_backtrace());
        if (!refusal.empty()) return fail(message, IRON_ML_ERR_DEVICE, refusal);
        return fail(message, IRON_ML_ERR_TORCH, without_kernel_source(e.what_without_backtrace()));
    } catch (const std::bad_alloc &) {
        return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception &e) {
        std::string refusal = cudnn_refusal_in(e.what());
        if (!refusal.empty()) return fail(message, IRON_ML_ERR_DEVICE, refusal);
        return fail(message, IRON_ML_ERR_BACKEND, without_kernel_source(e.what()));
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

// Throws a DeviceError when the bridge found cuDNN's libraries missing at
// load (iron_ml_bridge.cpp). The generated entries of the operators that
// call cuDNN without asking LibTorch's switch first (cudnn_convolution and
// the other cudnn_* operators) call it before LibTorch: cuDNN's front
// library ends the process when it cannot load the rest of cuDNN (#2810).
void require_cudnn(const char *op);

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

// A tensor's size and element type as an error message names them:
// "[3, 4] Float", the element type as Tensor.dtype_name gives it, and the
// layout when it is not the strided one.
inline std::string describe_tensor(const at::Tensor &t) {
    std::string s = "[";
    for (int64_t i = 0; i < t.dim(); i++) {
        if (i) s += ", ";
        s += std::to_string(t.size(i));
    }
    s += "] ";
    s += c10::toString(t.scalar_type());
    if (t.layout() != at::kStrided) {
        std::ostringstream layout;
        layout << t.layout();
        s += " " + layout.str();
    }
    return s;
}

// ── Arguments ───────────────────────────────────────────────────────────────

// The LibTorch device for an ABI device, checked before any work is
// queued on it: a CUDA request without CUDA, or for an index past the
// last device, is a recoverable error rather than a CUDA failure later.
inline c10::Device device_of(int32_t type, int64_t index) {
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

inline std::optional<c10::Device> opt_device(int32_t has, int32_t type, int64_t index) {
    if (!has) return std::nullopt;
    return device_of(type, index);
}

inline c10::ScalarType dtype_of(int32_t code) {
    switch (code) {
        case IRON_ML_DTYPE_FLOAT32: return at::kFloat;
        case IRON_ML_DTYPE_FLOAT64: return at::kDouble;
        case IRON_ML_DTYPE_FLOAT16: return at::kHalf;
        case IRON_ML_DTYPE_BFLOAT16: return at::kBFloat16;
        case IRON_ML_DTYPE_INT8: return at::kChar;
        case IRON_ML_DTYPE_INT16: return at::kShort;
        case IRON_ML_DTYPE_INT32: return at::kInt;
        case IRON_ML_DTYPE_INT64: return at::kLong;
        case IRON_ML_DTYPE_UINT8: return at::kByte;
        case IRON_ML_DTYPE_BOOL: return at::kBool;
        case IRON_ML_DTYPE_COMPLEX64: return at::kComplexFloat;
        case IRON_ML_DTYPE_COMPLEX128: return at::kComplexDouble;
        default: throw ArgumentError{"unknown element type " + std::to_string(code)};
    }
}

inline int32_t dtype_code(c10::ScalarType t) {
    switch (t) {
        case at::kFloat: return IRON_ML_DTYPE_FLOAT32;
        case at::kDouble: return IRON_ML_DTYPE_FLOAT64;
        case at::kHalf: return IRON_ML_DTYPE_FLOAT16;
        case at::kBFloat16: return IRON_ML_DTYPE_BFLOAT16;
        case at::kChar: return IRON_ML_DTYPE_INT8;
        case at::kShort: return IRON_ML_DTYPE_INT16;
        case at::kInt: return IRON_ML_DTYPE_INT32;
        case at::kLong: return IRON_ML_DTYPE_INT64;
        case at::kByte: return IRON_ML_DTYPE_UINT8;
        case at::kBool: return IRON_ML_DTYPE_BOOL;
        case at::kComplexFloat: return IRON_ML_DTYPE_COMPLEX64;
        case at::kComplexDouble: return IRON_ML_DTYPE_COMPLEX128;
        default: return IRON_ML_DTYPE_OTHER;
    }
}

inline std::optional<c10::ScalarType> opt_dtype(int32_t has, int32_t code) {
    if (!has) return std::nullopt;
    return dtype_of(code);
}

inline c10::Layout layout_of(int32_t code) {
    switch (code) {
        case IRON_ML_LAYOUT_STRIDED: return at::kStrided;
        case IRON_ML_LAYOUT_SPARSE: return at::kSparse;
        case IRON_ML_LAYOUT_SPARSE_CSR: return at::kSparseCsr;
        case IRON_ML_LAYOUT_SPARSE_CSC: return at::kSparseCsc;
        case IRON_ML_LAYOUT_SPARSE_BSR: return at::kSparseBsr;
        case IRON_ML_LAYOUT_SPARSE_BSC: return at::kSparseBsc;
        case IRON_ML_LAYOUT_MKLDNN: return at::kMkldnn;
        case IRON_ML_LAYOUT_JAGGED: return at::kJagged;
        default: throw ArgumentError{"unknown layout " + std::to_string(code)};
    }
}

inline std::optional<c10::Layout> opt_layout(int32_t has, int32_t code) {
    if (!has) return std::nullopt;
    return layout_of(code);
}

inline c10::MemoryFormat memory_format_of(int32_t code) {
    switch (code) {
        case IRON_ML_MEMORY_FORMAT_CONTIGUOUS: return c10::MemoryFormat::Contiguous;
        case IRON_ML_MEMORY_FORMAT_PRESERVE: return c10::MemoryFormat::Preserve;
        case IRON_ML_MEMORY_FORMAT_CHANNELS_LAST: return c10::MemoryFormat::ChannelsLast;
        case IRON_ML_MEMORY_FORMAT_CHANNELS_LAST_3D: return c10::MemoryFormat::ChannelsLast3d;
        default: throw ArgumentError{"unknown memory format " + std::to_string(code)};
    }
}

inline std::optional<c10::MemoryFormat> opt_memory_format(int32_t has, int32_t code) {
    if (!has) return std::nullopt;
    return memory_format_of(code);
}

inline at::Tensor &tensor_ref(const IronMlTensor *t, const char *what) {
    if (!t) throw ArgumentError{std::string("argument ") + what + " is not a tensor"};
    // A handle owns its at::Tensor; in-place and out= operators take it by
    // non-const reference and change the shared TensorImpl, never the
    // handle itself.
    return const_cast<IronMlTensor *>(t)->tensor;
}

inline std::optional<at::Tensor> opt_tensor(const IronMlTensor *t) {
    if (!t) return std::nullopt;
    return t->tensor;
}

inline std::vector<at::Tensor> tensor_list(IronMlTensor *const *items, int64_t n) {
    if (n < 0 || (n > 0 && !items)) throw ArgumentError{"no tensors given"};
    std::vector<at::Tensor> v;
    v.reserve(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; i++) {
        if (!items[i]) throw ArgumentError{"element " + std::to_string(i) + " is not a tensor"};
        v.push_back(items[i]->tensor);
    }
    return v;
}

inline c10::List<std::optional<at::Tensor>> opt_tensor_list(IronMlTensor *const *items, int64_t n) {
    if (n < 0 || (n > 0 && !items)) throw ArgumentError{"no tensors given"};
    c10::List<std::optional<at::Tensor>> v;
    v.reserve(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; i++)
        v.push_back(items[i] ? std::optional<at::Tensor>(items[i]->tensor) : std::nullopt);
    return v;
}

inline void check_buffer(const void *p, int64_t n) {
    if (n < 0 || (n > 0 && !p)) throw ArgumentError{"a list argument has no data"};
}

inline c10::IntArrayRef int_list(const int64_t *p, int64_t n) {
    check_buffer(p, n);
    return c10::IntArrayRef(p, static_cast<size_t>(n));
}

inline c10::SymIntArrayRef symint_list(const int64_t *p, int64_t n) {
    return c10::fromIntArrayRefSlow(int_list(p, n));
}

inline at::OptionalIntArrayRef opt_int_list(int32_t has, const int64_t *p, int64_t n) {
    if (!has) return std::nullopt;
    return int_list(p, n);
}

inline at::OptionalSymIntArrayRef opt_symint_list(int32_t has, const int64_t *p, int64_t n) {
    if (!has) return std::nullopt;
    return symint_list(p, n);
}

inline std::optional<int64_t> opt_int(int32_t has, int64_t v) {
    if (!has) return std::nullopt;
    return v;
}

inline std::optional<c10::SymInt> opt_symint(int32_t has, int64_t v) {
    if (!has) return std::nullopt;
    return c10::SymInt(v);
}

inline std::optional<double> opt_float(int32_t has, double v) {
    if (!has) return std::nullopt;
    return v;
}

inline std::optional<c10::ArrayRef<double>> opt_float_list(int32_t has, const double *p, int64_t n) {
    if (!has) return std::nullopt;
    check_buffer(p, n);
    return c10::ArrayRef<double>(p, static_cast<size_t>(n));
}

inline std::optional<bool> opt_bool(int32_t has, int32_t v) {
    if (!has) return std::nullopt;
    return v != 0;
}

template <size_t N>
std::array<bool, N> bool_array(const bool *p, int64_t n) {
    if (n != static_cast<int64_t>(N))
        throw ArgumentError{"a list of " + std::to_string(N) + " Bool values was expected, " +
                            std::to_string(n) + " were given"};
    std::array<bool, N> a{};
    for (size_t i = 0; i < N; i++) a[i] = p[i];
    return a;
}

inline c10::string_view string_arg(const char *p, int64_t n) {
    check_buffer(p, n);
    return c10::string_view(p ? p : "", static_cast<size_t>(n));
}

inline std::optional<c10::string_view> opt_string(int32_t has, const char *p, int64_t n) {
    if (!has) return std::nullopt;
    return string_arg(p, n);
}

inline at::Scalar scalar_arg(int64_t kind, int64_t i, double f) {
    switch (kind) {
        case IRON_ML_SCALAR_INT: return at::Scalar(i);
        case IRON_ML_SCALAR_FLOAT: return at::Scalar(f);
        case IRON_ML_SCALAR_BOOL: return at::Scalar(i != 0);
        default: throw ArgumentError{"unknown scalar kind " + std::to_string(kind)};
    }
}

inline std::optional<at::Scalar> opt_scalar(int64_t kind, int64_t i, double f) {
    if (kind < 0) return std::nullopt;
    return scalar_arg(kind, i, f);
}

// A Scalar[] argument: parallel kinds, integer and float parts.
inline std::vector<at::Scalar> scalar_list(const int64_t *kinds, const int64_t *ints,
                                           const double *floats, int64_t n) {
    check_buffer(kinds, n);
    check_buffer(ints, n);
    check_buffer(floats, n);
    std::vector<at::Scalar> out;
    out.reserve(static_cast<size_t>(n));
    for (int64_t k = 0; k < n; k++) out.push_back(scalar_arg(kinds[k], ints[k], floats[k]));
    return out;
}

inline std::optional<at::Generator> opt_generator(const IronMlGenerator *g) {
    if (!g) return std::nullopt;
    return g->generator;
}

// ── Results ─────────────────────────────────────────────────────────────────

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

template <size_t N, typename F>
IronMlStatus produce_tuple(IronMlTensor **out, char **message, F &&make) {
    if (out)
        for (size_t i = 0; i < N; i++) out[i] = nullptr;
    std::array<OwnedHandle, N> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slots"};
        auto result = make();
        size_t i = 0;
        std::apply([&](auto &&...t) { ((made[i++].reset(new_handle(at::Tensor(t)))), ...); }, result);
    });
    if (st == IRON_ML_OK)
        for (size_t i = 0; i < N; i++) out[i] = made[i].release();
    return st;
}

template <typename F>
IronMlStatus produce_list(IronMlTensor ***out, int64_t *count, char **message, F &&make) {
    if (out) *out = nullptr;
    if (count) *count = 0;
    std::vector<OwnedHandle> made;
    IronMlStatus st = checked(message, [&] {
        if (!out || !count) throw ArgumentError{"no output slot"};
        std::vector<at::Tensor> result = make();
        made.reserve(result.size());
        for (auto &t : result) made.emplace_back(new_handle(std::move(t)));
    });
    if (st != IRON_ML_OK) return st;
    IronMlTensor **items =
        static_cast<IronMlTensor **>(std::malloc(sizeof(IronMlTensor *) * (made.size() + 1)));
    if (!items) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    for (size_t i = 0; i < made.size(); i++) items[i] = made[i].release();
    *out = items;
    *count = static_cast<int64_t>(made.size());
    return st;
}

template <typename T, typename F>
IronMlStatus produce_value(T *out, char **message, F &&make) {
    T value{};
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        value = make();
    });
    if (st == IRON_ML_OK) *out = value;
    return st;
}

inline int64_t int_value(int64_t v) { return v; }
inline int64_t int_value(const c10::SymInt &v) { return v.expect_int(); }
inline bool bool_value(bool v) { return v; }
// Sizes are concrete here, so a symbolic Bool always has a value.
inline bool bool_value(const c10::SymBool &v) { return v.guard_bool(__FILE__, __LINE__); }

// c10::QScheme as the ml module's MlQScheme code (the enum's own values).
inline int32_t qscheme_code(c10::QScheme q) { return static_cast<int32_t>(q); }

// A tuple result that mixes tensors, tensor lists, floats and integers:
// every tensor in element order in an allocated array (like produce_list),
// sizes[k] the tensors element k holds (1 or the list's length; 0 for a
// number), floats[k] / ints[k] the value of a number element.
template <typename F>
IronMlStatus produce_mixed(IronMlTensor ***out, int64_t *count, int64_t *sizes, double *floats,
                           int64_t *ints, char **message, F &&make) {
    if (out) *out = nullptr;
    if (count) *count = 0;
    std::vector<OwnedHandle> made;
    std::vector<int64_t> sz;
    std::vector<double> fs;
    std::vector<int64_t> is;
    IronMlStatus st = checked(message, [&] {
        if (!out || !count || !sizes || !floats || !ints) throw ArgumentError{"no output slot"};
        auto result = make();
        std::apply([&](auto &&...e) {
            auto one = [&](auto &&v) {
                using V = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<V, at::Tensor>) {
                    made.emplace_back(new_handle(v));
                    sz.push_back(1); fs.push_back(0.0); is.push_back(0);
                } else if constexpr (std::is_same_v<V, std::vector<at::Tensor>>) {
                    for (auto &t : v) made.emplace_back(new_handle(t));
                    sz.push_back(static_cast<int64_t>(v.size())); fs.push_back(0.0); is.push_back(0);
                } else if constexpr (std::is_floating_point_v<V>) {
                    sz.push_back(0); fs.push_back(static_cast<double>(v)); is.push_back(0);
                } else {
                    sz.push_back(0); fs.push_back(0.0); is.push_back(int_value(v));
                }
            };
            (one(e), ...);
        }, result);
    });
    if (st != IRON_ML_OK) return st;
    IronMlTensor **items =
        static_cast<IronMlTensor **>(std::malloc(sizeof(IronMlTensor *) * (made.size() + 1)));
    if (!items) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    for (size_t i = 0; i < made.size(); i++) items[i] = made[i].release();
    for (size_t k = 0; k < sz.size(); k++) {
        sizes[k] = sz[k];
        floats[k] = fs[k];
        ints[k] = is[k];
    }
    *out = items;
    *count = static_cast<int64_t>(made.size());
    return st;
}

inline IronMlScalar scalar_value(const at::Scalar &s) {
    IronMlScalar r{IRON_ML_SCALAR_FLOAT, 0, 0.0};
    if (s.isBoolean()) {
        r.kind = IRON_ML_SCALAR_BOOL;
        r.i = s.toBool() ? 1 : 0;
        r.f = static_cast<double>(r.i);
    } else if (s.isIntegral(false)) {
        r.kind = IRON_ML_SCALAR_INT;
        r.i = s.toLong();
        r.f = static_cast<double>(r.i);
    } else if (s.isFloatingPoint()) {
        r.f = s.toDouble();
        r.i = static_cast<int64_t>(r.f);
    } else {
        throw ArgumentError{"the scalar is complex, which the ml module does not represent yet"};
    }
    return r;
}

// ── Arguments upstream uses as indices without checking ────────────────────
// A generated entry named in a `check` line of src/ml/gen/policy.txt calls
// the check there with its converted arguments before the operator.

// CTC's targets (#2844): LibTorch's CTC kernels, on the CPU and on CUDA,
// read log_probs at each target label without checking the label, so one
// outside [0, classes) reads outside the tensor (a loss from other memory,
// or a crash). This throws an ArgumentError naming the first such label
// (`what` is put before the message). Only the labels the target lengths
// count are looked at, as upstream ignores the padding of a row; a call
// whose shapes or element types upstream refuses anyway is left to it.
void check_ctc_labels(const char *what, const at::Tensor &log_probs, const at::Tensor &targets,
                      const at::Tensor &target_lengths);
void check_ctc_labels(const char *what, const at::Tensor &log_probs, const at::Tensor &targets,
                      c10::IntArrayRef target_lengths);

// The `check` of ctc_loss.IntList, ctc_loss.Tensor and the miopen_ctc_loss
// forms: (log_probs, targets, input_lengths, target_lengths, ...).
template <typename Lengths, typename... Rest>
void check_ctc_loss(const at::Tensor &log_probs, const at::Tensor &targets, const Lengths &,
                    const Lengths &target_lengths, const Rest &...) {
    check_ctc_labels("", log_probs, targets, target_lengths);
}

}  // namespace iron_ml

#endif  // IRON_ML_BRIDGE_INTERNAL_H
