// iron_ml_frontend.cpp -- the C++ frontend adapters of the ml bridge:
// autograd beyond the operators (stdlib/ml_autograd.iron) and archives
// (stdlib/ml_serialize.iron). The C declarations are in iron_ml_abi.h;
// every fallible entry runs through `checked` like the rest of the bridge.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <thread>

struct IronMlGuard {
    std::thread::id thread;
    int32_t kind;
    // One of these is set, by kind.
    std::unique_ptr<torch::AutoGradMode> grad;
    std::unique_ptr<c10::InferenceMode> inference;
    std::unique_ptr<torch::autograd::DetectAnomalyGuard> anomaly;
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
