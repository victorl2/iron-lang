// iron_ml_module.cpp -- torch::nn::Module behind the ml module's MlModule
// (stdlib/ml_nn.iron): plain modules for Iron-defined models, registration
// of parameters, buffers and submodules, enumeration, train/eval, device
// and element type moves, archives, and torch::nn::init. The built-in
// layers are made by the generated entries in iron_ml_nn.cpp.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <sstream>

using namespace iron_ml;

namespace iron_ml {
namespace {

IronMlModule *require_module(IronMlModule *m) {
    if (!m || !m->module) throw ArgumentError{"the module is not a module"};
    return m;
}

std::string name_of(const char *p, int64_t n, const char *what) {
    check_buffer(p, n);
    if (n == 0) throw ArgumentError{std::string(what) + " is empty"};
    return std::string(p, static_cast<size_t>(n));
}

// Names joined with '\n' (each followed by one) for the Iron side to split.
template <typename Items>
std::string join_keys(const Items &items) {
    std::string s;
    for (const auto &item : items) {
        s += item.key();
        s += '\n';
    }
    return s;
}

IronMlStatus named_out(std::vector<std::pair<std::string, at::Tensor>> items, char **names,
                       IronMlTensor ***out, int64_t *count, char **message) {
    std::string joined;
    for (const auto &p : items) {
        joined += p.first;
        joined += '\n';
    }
    IronMlStatus st = produce_list(out, count, message, [&] {
        std::vector<at::Tensor> ts;
        ts.reserve(items.size());
        for (auto &p : items) ts.push_back(p.second);
        return ts;
    });
    if (st == IRON_ML_OK) *names = copy_message(joined);
    return st;
}

torch::nn::init::NonlinearityType nonlinearity_of(int32_t code) {
    switch (code) {
        case IRON_ML_NONLINEARITY_LINEAR: return torch::kLinear;
        case IRON_ML_NONLINEARITY_CONV1D: return torch::kConv1D;
        case IRON_ML_NONLINEARITY_CONV2D: return torch::kConv2D;
        case IRON_ML_NONLINEARITY_CONV3D: return torch::kConv3D;
        case IRON_ML_NONLINEARITY_CONV_TRANSPOSE1D: return torch::kConvTranspose1D;
        case IRON_ML_NONLINEARITY_CONV_TRANSPOSE2D: return torch::kConvTranspose2D;
        case IRON_ML_NONLINEARITY_CONV_TRANSPOSE3D: return torch::kConvTranspose3D;
        case IRON_ML_NONLINEARITY_SIGMOID: return torch::kSigmoid;
        case IRON_ML_NONLINEARITY_TANH: return torch::kTanh;
        case IRON_ML_NONLINEARITY_RELU: return torch::kReLU;
        case IRON_ML_NONLINEARITY_LEAKY_RELU: return torch::kLeakyReLU;
        default: throw ArgumentError{"unknown nonlinearity " + std::to_string(code)};
    }
}

torch::nn::init::FanModeType fan_mode_of(int32_t code) {
    switch (code) {
        case IRON_ML_FAN_IN: return torch::kFanIn;
        case IRON_ML_FAN_OUT: return torch::kFanOut;
        default: throw ArgumentError{"unknown fan mode " + std::to_string(code)};
    }
}

}  // namespace

IronMlModule *new_module(std::shared_ptr<torch::nn::Module> m) {
    auto *h = new IronMlModule();
    h->module = std::move(m);
    return h;
}

}  // namespace iron_ml

extern "C" {

IronMlStatus iron_ml_module_new(const char *name, int64_t name_len, IronMlModule **out,
                                char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlModule> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        std::string n = name_of(name, name_len, "the module name");
        made.reset(new_module(std::make_shared<torch::nn::Module>(n)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_module_release(IronMlModule *m) {
    if (m && m->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete m;
}

char *iron_ml_module_name(IronMlModule *m) {
    try {
        return m && m->module ? copy_message(m->module->name()) : nullptr;
    } catch (...) {
        return nullptr;
    }
}

char *iron_ml_module_describe(IronMlModule *m) {
    try {
        if (!m || !m->module) return nullptr;
        std::ostringstream os;
        os << *m->module;
        return copy_message(os.str());
    } catch (...) {
        return nullptr;
    }
}

IronMlStatus iron_ml_module_register_parameter(IronMlModule *m, const char *name, int64_t name_len,
                                               const IronMlTensor *t, int32_t requires_grad,
                                               IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_module(m);
        std::string n = name_of(name, name_len, "the parameter name");
        at::Tensor v = t ? t->tensor : at::Tensor();
        return m->module->register_parameter(n, v, requires_grad != 0);
    });
}

IronMlStatus iron_ml_module_register_buffer(IronMlModule *m, const char *name, int64_t name_len,
                                            const IronMlTensor *t, IronMlTensor **out,
                                            char **message) {
    return produce(out, message, [&] {
        require_module(m);
        std::string n = name_of(name, name_len, "the buffer name");
        at::Tensor v = t ? t->tensor : at::Tensor();
        return m->module->register_buffer(n, v);
    });
}

IronMlStatus iron_ml_module_register_module(IronMlModule *m, const char *name, int64_t name_len,
                                            IronMlModule *child, char **message) {
    return checked(message, [&] {
        require_module(m);
        require_module(child);
        if (child->module == m->module) throw ArgumentError{"a module cannot hold itself"};
        std::string n = name_of(name, name_len, "the submodule name");
        m->module->register_module(n, child->module);
    });
}

IronMlStatus iron_ml_module_named_tensors(IronMlModule *m, int32_t buffers, int32_t recurse,
                                          char **names, IronMlTensor ***out, int64_t *count,
                                          char **message) {
    if (names) *names = nullptr;
    std::vector<std::pair<std::string, at::Tensor>> items;
    IronMlStatus st = checked(message, [&] {
        require_module(m);
        if (!names) throw ArgumentError{"no output slot"};
        auto dict = buffers ? m->module->named_buffers(recurse != 0)
                            : m->module->named_parameters(recurse != 0);
        for (const auto &item : dict) items.emplace_back(item.key(), item.value());
    });
    if (st != IRON_ML_OK) {
        if (out) *out = nullptr;
        if (count) *count = 0;
        return st;
    }
    return named_out(std::move(items), names, out, count, message);
}

IronMlStatus iron_ml_module_named_children(IronMlModule *m, int32_t recurse, char **names,
                                           IronMlModule ***out, int64_t *count, char **message) {
    if (names) *names = nullptr;
    if (out) *out = nullptr;
    if (count) *count = 0;
    std::vector<std::unique_ptr<IronMlModule>> made;
    std::string joined;
    IronMlStatus st = checked(message, [&] {
        require_module(m);
        if (!names || !out || !count) throw ArgumentError{"no output slot"};
        // recurse: every descendant (upstream named_modules without the
        // module itself); otherwise the direct children.
        auto dict = recurse ? m->module->named_modules("", false) : m->module->named_children();
        for (const auto &item : dict) {
            joined += item.key();
            joined += '\n';
            made.emplace_back(new_module(item.value()));
        }
    });
    if (st != IRON_ML_OK) return st;
    auto **items =
        static_cast<IronMlModule **>(std::malloc(sizeof(IronMlModule *) * (made.size() + 1)));
    if (!items) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    for (size_t i = 0; i < made.size(); i++) items[i] = made[i].release();
    *out = items;
    *count = static_cast<int64_t>(made.size());
    *names = copy_message(joined);
    return st;
}

void iron_ml_modules_free(IronMlModule **items) { std::free(items); }

IronMlStatus iron_ml_module_train(IronMlModule *m, int32_t on, char **message) {
    return checked(message, [&] {
        require_module(m);
        m->module->train(on != 0);
    });
}

int32_t iron_ml_module_is_training(IronMlModule *m) {
    return m && m->module && m->module->is_training() ? 1 : 0;
}

IronMlStatus iron_ml_module_to(IronMlModule *m, int32_t has_device, int32_t device_type,
                               int64_t device_index, int32_t has_dtype, int32_t dtype,
                               char **message) {
    return checked(message, [&] {
        require_module(m);
        if (has_device && has_dtype)
            m->module->to(device_of(device_type, device_index), dtype_of(dtype));
        else if (has_device)
            m->module->to(device_of(device_type, device_index));
        else if (has_dtype)
            m->module->to(dtype_of(dtype));
    });
}

IronMlStatus iron_ml_module_zero_grad(IronMlModule *m, int32_t set_to_none, char **message) {
    return checked(message, [&] {
        require_module(m);
        m->module->zero_grad(set_to_none != 0);
    });
}

IronMlStatus iron_ml_module_save(IronMlModule *m, IronMlOutputArchive *a, char **message) {
    return checked(message, [&] {
        require_module(m);
        if (!a) throw ArgumentError{"the archive is not an archive"};
        m->module->save(a->archive);
    });
}

IronMlStatus iron_ml_module_load(IronMlModule *m, IronMlInputArchive *a, char **message) {
    return checked(message, [&] {
        require_module(m);
        if (!a) throw ArgumentError{"the archive is not an archive"};
        m->module->load(a->archive);
    });
}

// ── torch::nn::init ─────────────────────────────────────────────────────────

IronMlStatus iron_ml_init_calculate_gain(int32_t nonlinearity, double param, double *out,
                                         char **message) {
    return produce_value(out, message, [&] {
        return torch::nn::init::calculate_gain(nonlinearity_of(nonlinearity), param);
    });
}

IronMlStatus iron_ml_init_apply(int32_t kind, const IronMlTensor *t, double a, double b,
                                int32_t mode, int32_t nonlinearity, IronMlTensor **out,
                                char **message) {
    return produce(out, message, [&]() -> at::Tensor {
        at::Tensor x = tensor_ref(t, "tensor");
        switch (kind) {
            case IRON_ML_INIT_CONSTANT: return torch::nn::init::constant_(x, a);
            case IRON_ML_INIT_DIRAC: return torch::nn::init::dirac_(x);
            case IRON_ML_INIT_EYE: return torch::nn::init::eye_(x);
            case IRON_ML_INIT_NORMAL: return torch::nn::init::normal_(x, a, b);
            case IRON_ML_INIT_ONES: return torch::nn::init::ones_(x);
            case IRON_ML_INIT_ORTHOGONAL: return torch::nn::init::orthogonal_(x, a);
            case IRON_ML_INIT_SPARSE: return torch::nn::init::sparse_(x, a, b);
            case IRON_ML_INIT_UNIFORM: return torch::nn::init::uniform_(x, a, b);
            case IRON_ML_INIT_KAIMING_NORMAL:
                return torch::nn::init::kaiming_normal_(x, a, fan_mode_of(mode),
                                                        nonlinearity_of(nonlinearity));
            case IRON_ML_INIT_KAIMING_UNIFORM:
                return torch::nn::init::kaiming_uniform_(x, a, fan_mode_of(mode),
                                                         nonlinearity_of(nonlinearity));
            case IRON_ML_INIT_XAVIER_NORMAL: return torch::nn::init::xavier_normal_(x, a);
            case IRON_ML_INIT_XAVIER_UNIFORM: return torch::nn::init::xavier_uniform_(x, a);
            case IRON_ML_INIT_ZEROS: return torch::nn::init::zeros_(x);
            default: throw ArgumentError{"unknown initialization " + std::to_string(kind)};
        }
    });
}

// ── torch::nn::utils ────────────────────────────────────────────────────────

IronMlStatus iron_ml_clip_grad_norm(IronMlTensor *const *params, int64_t n, double max_norm,
                                    double norm_type, int32_t error_if_nonfinite, double *total,
                                    char **message) {
    return produce_value(total, message, [&] {
        std::vector<at::Tensor> ps = tensor_list(params, n);
        return torch::nn::utils::clip_grad_norm_(ps, max_norm, norm_type, error_if_nonfinite != 0);
    });
}

IronMlStatus iron_ml_clip_grad_value(IronMlTensor *const *params, int64_t n, double clip_value,
                                     char **message) {
    return checked(message, [&] {
        std::vector<at::Tensor> ps = tensor_list(params, n);
        torch::nn::utils::clip_grad_value_(ps, clip_value);
    });
}

IronMlStatus iron_ml_parameters_to_vector(IronMlTensor *const *params, int64_t n,
                                          IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        return torch::nn::utils::parameters_to_vector(tensor_list(params, n));
    });
}

IronMlStatus iron_ml_vector_to_parameters(const IronMlTensor *vec, IronMlTensor *const *params,
                                          int64_t n, char **message) {
    return checked(message, [&] {
        torch::nn::utils::vector_to_parameters(tensor_ref(vec, "vector"), tensor_list(params, n));
    });
}

}  // extern "C"
