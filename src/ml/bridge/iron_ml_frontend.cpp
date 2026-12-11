// iron_ml_frontend.cpp -- the C++ frontend adapters of the ml bridge:
// autograd beyond the operators (stdlib/ml_autograd.iron) and archives
// (stdlib/ml_serialize.iron). The C declarations are in iron_ml_abi.h;
// every fallible entry runs through `checked` like the rest of the bridge.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <ATen/Parallel.h>
#include <ATen/autocast_mode.h>
#include <ATen/detail/CUDAHooksInterface.h>

#include <cstdlib>
#include <mutex>
#include <thread>

// An autocast region (upstream torch.autocast): the state it replaced on
// its thread, restored when it ends.
struct IronMlAutocast {
    c10::DeviceType device;
    bool was_enabled;
    c10::ScalarType was_dtype;
};

struct IronMlGuard {
    std::thread::id thread;
    int32_t kind;
    // One of these is set, by kind.
    std::unique_ptr<torch::AutoGradMode> grad;
    std::unique_ptr<c10::InferenceMode> inference;
    std::unique_ptr<torch::autograd::DetectAnomalyGuard> anomaly;
    std::unique_ptr<IronMlAutocast> autocast;
};

namespace iron_ml {
namespace {

std::string key_of(const char *key, int64_t len) {
    check_buffer(key, len);
    if (len == 0) throw ArgumentError{"an archive key is empty"};
    return std::string(key, static_cast<size_t>(len));
}

std::string path_of(const char *path, int64_t len) {
    check_buffer(path, len);
    if (len == 0) throw ArgumentError{"the path is empty"};
    return std::string(path, static_cast<size_t>(len));
}

std::optional<c10::Device> load_device(int32_t type, int64_t index) {
    if (type < 0) return std::nullopt;
    return device_of(type, index);
}

const IronMlTensor *require(const IronMlTensor *t, const char *what) {
    if (!t) throw ArgumentError{std::string(what) + " is not a tensor"};
    return t;
}

template <typename A>
A *require_archive(A *a) {
    if (!a) throw ArgumentError{"the archive is not an archive"};
    return a;
}

std::optional<bool> retain_of(int32_t v) {
    if (v < 0) return std::nullopt;
    return v != 0;
}

}  // namespace
}  // namespace iron_ml

using namespace iron_ml;

extern "C" {

// ── Autograd ────────────────────────────────────────────────────────────────

IronMlStatus iron_ml_tensor_backward_with(const IronMlTensor *t, const IronMlTensor *gradient,
                                          int32_t retain_graph, int32_t create_graph,
                                          IronMlTensor *const *inputs, int64_t n,
                                          char **message) {
    return checked(message, [&] {
        require(t, "the receiver");
        at::Tensor g = gradient ? gradient->tensor : at::Tensor();
        std::vector<at::Tensor> in = tensor_list(inputs, n);
        t->tensor.backward(g, retain_of(retain_graph), create_graph != 0,
                           in.empty() ? std::nullopt
                                      : std::optional<at::TensorList>(at::TensorList(in)));
    });
}

IronMlStatus iron_ml_tensor_set_grad(const IronMlTensor *t, const IronMlTensor *g,
                                     char **message) {
    return checked(message, [&] {
        require(t, "the receiver");
        at::Tensor &self = const_cast<IronMlTensor *>(t)->tensor;
        if (!self.defined()) throw ArgumentError{"the tensor is undefined"};
        self.mutable_grad() = g ? g->tensor : at::Tensor();
    });
}

char *iron_ml_tensor_grad_fn_name(const IronMlTensor *t) {
    try {
        if (!t || !t->tensor.defined()) return nullptr;
        const auto &fn = t->tensor.grad_fn();
        if (!fn) return nullptr;
        return copy_message(fn->name());
    } catch (...) {
        return nullptr;
    }
}

IronMlStatus iron_ml_autograd_grad(IronMlTensor *const *outputs, int64_t n_out,
                                   IronMlTensor *const *inputs, int64_t n_in,
                                   IronMlTensor *const *grad_outputs, int64_t n_go,
                                   int32_t retain_graph, int32_t create_graph,
                                   int32_t allow_unused, IronMlTensor ***out, char **message) {
    int64_t count = 0;
    IronMlStatus st = produce_list(out, &count, message, [&] {
        std::vector<at::Tensor> outs = tensor_list(outputs, n_out);
        std::vector<at::Tensor> ins = tensor_list(inputs, n_in);
        if (n_go < 0 || (n_go > 0 && !grad_outputs)) throw ArgumentError{"no gradients given"};
        std::vector<at::Tensor> gos;
        for (int64_t i = 0; i < n_go; i++)
            gos.push_back(grad_outputs[i] ? grad_outputs[i]->tensor : at::Tensor());
        return torch::autograd::grad(outs, ins, gos, retain_of(retain_graph), create_graph != 0,
                                     allow_unused != 0);
    });
    // produce_list makes a handle per element; an unused input's undefined
    // gradient becomes NULL.
    if (st == IRON_ML_OK) {
        for (int64_t i = 0; i < count; i++) {
            IronMlTensor *h = (*out)[i];
            if (h && !h->tensor.defined()) {
                delete_handle(h);
                (*out)[i] = nullptr;
            }
        }
    }
    return st;
}

int32_t iron_ml_grad_mode_enabled(void) { return at::GradMode::is_enabled() ? 1 : 0; }

void iron_ml_grad_mode_set(int32_t on) { at::GradMode::set_enabled(on != 0); }

int32_t iron_ml_inference_mode_enabled(void) { return c10::InferenceMode::is_enabled() ? 1 : 0; }

int32_t iron_ml_anomaly_mode_enabled(void) {
    return torch::autograd::AnomalyMode::is_enabled() ? 1 : 0;
}

void iron_ml_anomaly_mode_set(int32_t on, int32_t check_nan) {
    torch::autograd::AnomalyMode::set_enabled(on != 0, check_nan != 0);
}

IronMlGuard *iron_ml_guard_new(int32_t kind, int32_t on) {
    try {
        auto g = std::make_unique<IronMlGuard>();
        g->thread = std::this_thread::get_id();
        g->kind = kind;
        switch (kind) {
            case IRON_ML_GUARD_GRAD: g->grad = std::make_unique<torch::AutoGradMode>(on != 0); break;
            case IRON_ML_GUARD_INFERENCE: g->inference = std::make_unique<c10::InferenceMode>(on != 0); break;
            case IRON_ML_GUARD_ANOMALY:
                g->anomaly = std::make_unique<torch::autograd::DetectAnomalyGuard>(on != 0);
                break;
            default: return nullptr;
        }
        return g.release();
    } catch (...) {
        return nullptr;
    }
}

void iron_ml_guard_release(IronMlGuard *g) {
    if (!g) return;
    if (g->thread != std::this_thread::get_id()) {
        // The modes belong to the thread that made the guard: restoring
        // them here would change this thread's. The guard objects are
        // dropped without running their destructors.
        (void)g->grad.release();
        (void)g->inference.release();
        (void)g->anomaly.release();
    } else if (g->autocast) {
        try {
            if (at::autocast::decrement_nesting() == 0) at::autocast::clear_cache();
            at::autocast::set_autocast_enabled(g->autocast->device, g->autocast->was_enabled);
            at::autocast::set_autocast_dtype(g->autocast->device, g->autocast->was_dtype);
        } catch (...) {
        }
    }
    delete g;
}

// ── Archives ────────────────────────────────────────────────────────────────

IronMlStatus iron_ml_output_archive_new(IronMlOutputArchive **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlOutputArchive> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        made = std::make_unique<IronMlOutputArchive>();
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_output_archive_release(IronMlOutputArchive *a) {
    if (a && a->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete a;
}

IronMlStatus iron_ml_output_archive_write_tensor(IronMlOutputArchive *a, const char *key,
                                                 int64_t key_len, const IronMlTensor *t,
                                                 int32_t is_buffer, char **message) {
    return checked(message, [&] {
        require_archive(a);
        std::string k = key_of(key, key_len);
        require(t, "the value");
        a->archive.write(k, t->tensor, is_buffer != 0);
    });
}

IronMlStatus iron_ml_output_archive_write_archive(IronMlOutputArchive *a, const char *key,
                                                  int64_t key_len, IronMlOutputArchive *child,
                                                  char **message) {
    return checked(message, [&] {
        require_archive(a);
        require_archive(child);
        if (a == child) throw ArgumentError{"an archive cannot hold itself"};
        a->archive.write(key_of(key, key_len), child->archive);
    });
}

IronMlStatus iron_ml_output_archive_write_value(IronMlOutputArchive *a, const char *key,
                                                int64_t key_len, int32_t kind, int64_t i,
                                                double f, const char *s, int64_t s_len,
                                                char **message) {
    return checked(message, [&] {
        require_archive(a);
        std::string k = key_of(key, key_len);
        switch (kind) {
            case IRON_ML_VALUE_INT: a->archive.write(k, c10::IValue(i)); break;
            case IRON_ML_VALUE_FLOAT: a->archive.write(k, c10::IValue(f)); break;
            case IRON_ML_VALUE_BOOL: a->archive.write(k, c10::IValue(i != 0)); break;
            case IRON_ML_VALUE_STRING:
                check_buffer(s, s_len);
                a->archive.write(k, c10::IValue(std::string(s ? s : "", static_cast<size_t>(s_len))));
                break;
            default: throw ArgumentError{"unknown value kind " + std::to_string(kind)};
        }
    });
}

IronMlStatus iron_ml_output_archive_save_to(IronMlOutputArchive *a, const char *path,
                                            int64_t path_len, char **message) {
    return checked(message, [&] {
        require_archive(a);
        a->archive.save_to(path_of(path, path_len));
    });
}

IronMlStatus iron_ml_input_archive_load(const char *path, int64_t path_len, int32_t device_type,
                                        int64_t device_index, IronMlInputArchive **out,
                                        char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlInputArchive> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        std::string p = path_of(path, path_len);
        auto device = load_device(device_type, device_index);
        made = std::make_unique<IronMlInputArchive>();
        made->archive.load_from(p, device);
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_input_archive_release(IronMlInputArchive *a) {
    if (a && a->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete a;
}

IronMlStatus iron_ml_input_archive_keys(IronMlInputArchive *a, char **keys, char **message) {
    if (keys) *keys = nullptr;
    std::string joined;
    IronMlStatus st = checked(message, [&] {
        require_archive(a);
        if (!keys) throw ArgumentError{"no output slot"};
        for (const auto &k : a->archive.keys()) {
            joined += k;
            joined += '\n';
        }
    });
    if (st == IRON_ML_OK) *keys = copy_message(joined);
    return st;
}

IronMlStatus iron_ml_input_archive_read_tensor(IronMlInputArchive *a, const char *key,
                                               int64_t key_len, int32_t is_buffer, int32_t try_,
                                               IronMlTensor **out, char **message) {
    if (out) *out = nullptr;
    OwnedHandle made;
    IronMlStatus st = checked(message, [&] {
        require_archive(a);
        if (!out) throw ArgumentError{"no output slot"};
        std::string k = key_of(key, key_len);
        at::Tensor t;
        if (try_) {
            if (!a->archive.try_read(k, t, is_buffer != 0)) return;
        } else {
            a->archive.read(k, t, is_buffer != 0);
        }
        made.reset(new_handle(std::move(t)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_input_archive_read_archive(IronMlInputArchive *a, const char *key,
                                                int64_t key_len, IronMlInputArchive **out,
                                                char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlInputArchive> made;
    IronMlStatus st = checked(message, [&] {
        require_archive(a);
        if (!out) throw ArgumentError{"no output slot"};
        made = std::make_unique<IronMlInputArchive>();
        a->archive.read(key_of(key, key_len), made->archive);
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_input_archive_read_value(IronMlInputArchive *a, const char *key,
                                              int64_t key_len, int32_t kind, int64_t *i,
                                              double *f, char **s, char **message) {
    if (s) *s = nullptr;
    int64_t iv = 0;
    double fv = 0.0;
    std::string sv;
    IronMlStatus st = checked(message, [&] {
        require_archive(a);
        if (!i || !f || !s) throw ArgumentError{"no output slot"};
        std::string k = key_of(key, key_len);
        c10::IValue v;
        a->archive.read(k, v);
        switch (kind) {
            case IRON_ML_VALUE_INT:
                TORCH_CHECK_TYPE(v.isInt(), "the value of '" + k + "' is a " + v.tagKind() + ", not an int");
                iv = v.toInt();
                break;
            case IRON_ML_VALUE_FLOAT:
                TORCH_CHECK_TYPE(v.isDouble(), "the value of '" + k + "' is a " + v.tagKind() + ", not a float");
                fv = v.toDouble();
                break;
            case IRON_ML_VALUE_BOOL:
                TORCH_CHECK_TYPE(v.isBool(), "the value of '" + k + "' is a " + v.tagKind() + ", not a bool");
                iv = v.toBool() ? 1 : 0;
                break;
            case IRON_ML_VALUE_STRING:
                TORCH_CHECK_TYPE(v.isString(), "the value of '" + k + "' is a " + v.tagKind() + ", not a string");
                sv = v.toStringRef();
                break;
            default: throw ArgumentError{"unknown value kind " + std::to_string(kind)};
        }
    });
    if (st == IRON_ML_OK) {
        *i = iv;
        *f = fv;
        if (kind == IRON_ML_VALUE_STRING) *s = copy_message(sv);
    }
    return st;
}

IronMlStatus iron_ml_save_tensors(IronMlTensor *const *items, int64_t n, const char *path,
                                  int64_t path_len, char **message) {
    return checked(message, [&] {
        std::vector<at::Tensor> ts = tensor_list(items, n);
        torch::save(ts, path_of(path, path_len));
    });
}

IronMlStatus iron_ml_load_tensors(const char *path, int64_t path_len, IronMlTensor ***out,
                                  int64_t *count, char **message) {
    return produce_list(out, count, message, [&] {
        std::vector<at::Tensor> ts;
        torch::load(ts, path_of(path, path_len));
        return ts;
    });
}

}  // extern "C"

// ── Autocast ────────────────────────────────────────────────────────────────

namespace {

c10::DeviceType autocast_device(int32_t type) {
    if (type == IRON_ML_DEVICE_CPU) return c10::DeviceType::CPU;
    if (type == IRON_ML_DEVICE_CUDA) return c10::DeviceType::CUDA;
    throw iron_ml::ArgumentError{"unknown device type " + std::to_string(type)};
}

}  // namespace

IronMlStatus iron_ml_autocast_guard_new(int32_t device_type, int32_t dtype, IronMlGuard **out,
                                        char **message) {
    using namespace iron_ml;
    if (out) *out = nullptr;
    return checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        c10::DeviceType dev = autocast_device(device_type);
        if (dev == c10::DeviceType::CUDA) (void)device_of(device_type, 0);
        c10::ScalarType st = dtype_of(dtype);
        if (st != at::kHalf && st != at::kBFloat16)
            throw ArgumentError{std::string("autocast lowers precision to Float16 or BFloat16, not ") +
                                c10::toString(st)};
        auto g = std::make_unique<IronMlGuard>();
        g->thread = std::this_thread::get_id();
        g->kind = -1;
        g->autocast = std::make_unique<IronMlAutocast>(IronMlAutocast{
            dev, at::autocast::is_autocast_enabled(dev), at::autocast::get_autocast_dtype(dev)});
        at::autocast::set_autocast_enabled(dev, true);
        at::autocast::set_autocast_dtype(dev, st);
        at::autocast::increment_nesting();
        *out = g.release();
    });
}

int32_t iron_ml_autocast_enabled(int32_t device_type) {
    try {
        return at::autocast::is_autocast_enabled(autocast_device(device_type)) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// ── Reproducibility and runtime switches ────────────────────────────────────

namespace {

bool cuda_build_available() {
    return std::string(IRON_ML_BACKEND_KIND) == "cuda" && torch::cuda::is_available();
}

// The process environment is read and written under one lock: setenv is
// not safe against a concurrent getenv in another thread of the bridge.
std::mutex env_lock;

std::string cublas_config() {
    std::lock_guard<std::mutex> lock(env_lock);
    const char *v = std::getenv("CUBLAS_WORKSPACE_CONFIG");
    return v ? std::string(v) : std::string();
}

// ":SIZE:COUNT" repeated, each a positive decimal number.
bool well_formed_cublas_config(const std::string &v) {
    if (v.empty()) return false;
    size_t i = 0;
    int fields = 0;
    while (i < v.size()) {
        if (v[i] != ':') return false;
        size_t j = ++i;
        while (j < v.size() && v[j] >= '0' && v[j] <= '9') j++;
        if (j == i || (j - i) > 9) return false;
        fields++;
        i = j;
    }
    return fields % 2 == 0;
}

}  // namespace

int32_t iron_ml_cuda_work_started(void) {
    try {
        if (!cuda_build_available()) return 0;
        auto n = static_cast<c10::DeviceIndex>(torch::cuda::device_count());
        for (c10::DeviceIndex i = 0; i < n; i++)
            if (at::detail::getCUDAHooks().hasPrimaryContext(i)) return 1;
        return 0;
    } catch (...) {
        return 0;
    }
}

int32_t iron_ml_cudnn_is_available(void) {
    try {
        return cuda_build_available() && at::globalContext().userEnabledCuDNN() &&
                       torch::cuda::cudnn_is_available()
                   ? 1
                   : 0;
    } catch (...) {
        return 0;
    }
}

IronMlStatus iron_ml_set_deterministic_algorithms(int32_t on, int32_t warn_only, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        at::globalContext().setDeterministicAlgorithms(on != 0, warn_only != 0);
    });
}

int32_t iron_ml_deterministic_algorithms(void) {
    return at::globalContext().deterministicAlgorithms() ? 1 : 0;
}

int32_t iron_ml_deterministic_algorithms_warn_only(void) {
    return at::globalContext().deterministicAlgorithmsWarnOnly() ? 1 : 0;
}

IronMlStatus iron_ml_flag_set(int32_t flag, int32_t on, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        auto &c = at::globalContext();
        switch (flag) {
            case IRON_ML_FLAG_CUDNN_DETERMINISTIC: c.setDeterministicCuDNN(on != 0); break;
            case IRON_ML_FLAG_CUDNN_BENCHMARK: c.setBenchmarkCuDNN(on != 0); break;
            case IRON_ML_FLAG_CUBLAS_TF32: c.setAllowTF32CuBLAS(on != 0); break;
            case IRON_ML_FLAG_CUDNN_TF32: c.setAllowTF32CuDNN(on != 0); break;
            default: throw ArgumentError{"unknown switch " + std::to_string(flag)};
        }
    });
}

int32_t iron_ml_flag(int32_t flag) {
    try {
        auto &c = at::globalContext();
        switch (flag) {
            case IRON_ML_FLAG_CUDNN_DETERMINISTIC: return c.deterministicCuDNN() ? 1 : 0;
            case IRON_ML_FLAG_CUDNN_BENCHMARK: return c.benchmarkCuDNN() ? 1 : 0;
            case IRON_ML_FLAG_CUBLAS_TF32: return c.allowTF32CuBLAS() ? 1 : 0;
            case IRON_ML_FLAG_CUDNN_TF32: return c.allowTF32CuDNN() ? 1 : 0;
            default: return -1;
        }
    } catch (...) {
        return -1;
    }
}

IronMlStatus iron_ml_set_float32_matmul_precision(int32_t precision, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        static const char *names[] = {"highest", "high", "medium"};
        if (precision < 0 || precision > 2)
            throw ArgumentError{"unknown matmul precision " + std::to_string(precision)};
        at::globalContext().setFloat32MatmulPrecision(names[precision]);
    });
}

int32_t iron_ml_float32_matmul_precision(void) {
    try {
        switch (at::globalContext().float32MatmulPrecision()) {
            case at::Float32MatmulPrecision::HIGHEST: return 0;
            case at::Float32MatmulPrecision::HIGH: return 1;
            case at::Float32MatmulPrecision::MEDIUM: return 2;
        }
    } catch (...) {
    }
    return -1;
}

IronMlStatus iron_ml_set_num_threads(int64_t n, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        if (n < 1 || n > 65536) throw ArgumentError{"a thread count of " + std::to_string(n)};
        at::set_num_threads(static_cast<int>(n));
    });
}

int64_t iron_ml_num_threads(void) { return static_cast<int64_t>(at::get_num_threads()); }

IronMlStatus iron_ml_set_num_interop_threads(int64_t n, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        if (n < 1 || n > 65536) throw ArgumentError{"a thread count of " + std::to_string(n)};
        at::set_num_interop_threads(static_cast<int>(n));
    });
}

int64_t iron_ml_num_interop_threads(void) { return static_cast<int64_t>(at::get_num_interop_threads()); }

IronMlStatus iron_ml_set_cublas_workspace_config(const char *config, int64_t len, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        check_buffer(config, len);
        std::string v(config ? config : "", static_cast<size_t>(len));
        if (!well_formed_cublas_config(v))
            throw ArgumentError{"CUBLAS_WORKSPACE_CONFIG \"" + v +
                                "\" is not \":SIZE:COUNT\" (such as \":4096:8\")"};
        std::string now = cublas_config();
        if (now == v) return;
        if (iron_ml_cuda_work_started())
            throw ArgumentError{"CUDA work has already run in this process, so cuBLAS has read "
                                "CUBLAS_WORKSPACE_CONFIG (" +
                                (now.empty() ? std::string("unset") : "\"" + now + "\"") +
                                "): set it before the first CUDA operation"};
        std::lock_guard<std::mutex> lock(env_lock);
#if defined(_WIN32)
        if (_putenv_s("CUBLAS_WORKSPACE_CONFIG", v.c_str()) != 0)
#else
        if (setenv("CUBLAS_WORKSPACE_CONFIG", v.c_str(), 1) != 0)
#endif
            throw ArgumentError{"could not set CUBLAS_WORKSPACE_CONFIG"};
    });
}

char *iron_ml_cublas_workspace_config(void) {
    std::string v = cublas_config();
    if (v.empty()) return nullptr;
    return iron_ml::copy_message(v);
}
