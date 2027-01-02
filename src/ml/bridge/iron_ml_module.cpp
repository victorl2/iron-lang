// iron_ml_module.cpp -- torch::nn::Module behind the ml module's MlModule
// (stdlib/ml_nn.iron): plain modules for Iron-defined models, registration
// of parameters, buffers and submodules, enumeration, train/eval, device
// and element type moves, archives, and torch::nn::init. The built-in
// layers are made by the generated entries in iron_ml_nn.cpp.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <ATen/MemoryOverlap.h>

#include <map>
#include <set>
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

// A tensor of the module and the tensor the archive holds under its key.
struct LoadedTensor {
    at::Tensor own;
    at::Tensor read;
    std::string name;
};

// The keys of a module and of an archive that do not match (#2450). Every
// one is counted, and the first of them are spelled out.
struct ArchiveDifferences {
    static constexpr int64_t kListed = 12;
    int64_t count = 0;
    std::string listed;

    void add(const std::string &line) {
        count++;
        if (count > kListed) return;
        if (!listed.empty()) listed += "; ";
        listed += line;
    }
    std::string text() const {
        if (count <= kListed) return listed;
        return listed + "; and " + std::to_string(count - kListed) + " more";
    }
};

// Module::load, without the writing: the parameters, the buffers and the
// submodules that Module::save writes (a submodule that is not
// serializable is not written) are looked up in the archive under their
// names, and every tensor and nested archive of the archive must be one
// of them. A tensor must have the size and the element type of the
// module's. LibTorch's own load
// compares neither: it makes the module's tensor the archive's, whatever
// its size, reads the bytes of another element type as the module's, and
// passes over a key the module does not have.
void match_module(torch::nn::Module &module, torch::serialize::InputArchive &archive,
                  const std::string &prefix, ArchiveDifferences &differences,
                  std::vector<LoadedTensor> &loaded) {
    std::vector<std::string> keys = archive.keys();
    std::set<std::string> in_archive(keys.begin(), keys.end());
    std::set<std::string> in_module;

    auto tensor = [&](const std::string &key, const at::Tensor &own, bool is_buffer) {
        if (!own.defined()) return;
        const char *kind = is_buffer ? "buffer" : "parameter";
        const std::string name = "'" + prefix + key + "'";
        in_module.insert(key);
        at::Tensor read;
        bool found = false;
        try {
            found = archive.try_read(key, read, is_buffer);
        } catch (const c10::Error &e) {
            differences.add(name + " cannot be read from the archive: " +
                            std::string(e.what_without_backtrace()));
            return;
        }
        if (!found || !read.defined()) {
            if (in_archive.count(key))
                differences.add(name + " is a " + kind + " of the module and not a tensor in the archive");
            else
                differences.add(name + " (" + kind + " " + describe_tensor(own) + ") is missing from the archive");
            return;
        }
        if (read.sizes() != own.sizes() || read.scalar_type() != own.scalar_type() ||
            read.layout() != own.layout()) {
            differences.add(name + " is " + describe_tensor(read) + " in the archive and " +
                            describe_tensor(own) + " in the module");
            return;
        }
        // copy_ between sparse compressed tensors needs the same number of
        // stored elements.
        if (own.layout() != at::kStrided && own.layout() != at::kSparse && own._nnz() != read._nnz()) {
            differences.add(name + " has " + std::to_string(read._nnz()) + " stored elements in the archive and " +
                            std::to_string(own._nnz()) + " in the module");
            return;
        }
        // What copy_ would refuse after other tensors were written: a
        // tensor with a dimension of stride 0 (an expanded one), and a
        // tensor made in inference mode written outside it.
        if (own.layout() == at::kStrided && at::has_internal_overlap(own) == at::MemOverlap::Yes) {
            differences.add(name + " cannot be loaded in place: its elements share memory in the module");
            return;
        }
        if (own.is_inference() && !c10::InferenceMode::is_enabled()) {
            differences.add(name + " cannot be loaded in place: the module's tensor was made in inference mode");
            return;
        }
        loaded.push_back({own, read, name});
    };
    for (auto &p : module.named_parameters(false)) tensor(p.key(), p.value(), false);
    for (auto &b : module.named_buffers(false)) tensor(b.key(), b.value(), true);

    for (auto &child : module.named_children()) {
        if (!child.value() || !child.value()->is_serializable()) continue;
        in_module.insert(child.key());
        torch::serialize::InputArchive child_archive;
        bool found = false;
        try {
            found = archive.try_read(child.key(), child_archive);
        } catch (const c10::Error &) {
            found = false;
        }
        if (!found) {
            if (in_archive.count(child.key()))
                differences.add("'" + prefix + child.key() +
                                "' is a submodule of the module and not one in the archive");
            else
                differences.add("'" + prefix + child.key() + "' (submodule) is missing from the archive");
            continue;
        }
        match_module(*child.value(), child_archive, prefix + child.key() + ".", differences, loaded);
    }

    // A key the module does not have is a difference when it is a tensor
    // or a nested archive: the state of another architecture. A number, a
    // Bool or a string beside the module's keys is not part of any
    // module's state (a scripted module's `training`, an epoch count) and
    // is passed over, as Module::load passes over it.
    for (const std::string &key : keys) {
        if (in_module.count(key)) continue;
        at::Tensor t;
        torch::serialize::InputArchive nested;
        bool state = false;
        const char *what = "tensor";
        try {
            state = archive.try_read(key, t);
        } catch (const c10::Error &) {
            state = true;
        }
        if (!state) {
            what = "submodule";
            try {
                state = archive.try_read(key, nested);
            } catch (const c10::Error &) {
                state = false;
            }
        }
        if (state)
            differences.add("'" + prefix + key + "' is a " + what +
                            " of the archive and not in the module");
    }
}

// Whether a holds the values of b, element for element (a NaN is the
// value NaN).
bool same_values(const at::Tensor &a, const at::Tensor &b) {
    at::Tensor x = a.detach(), y = b.detach().to(a.device());
    if (x.sizes() != y.sizes() || x.scalar_type() != y.scalar_type()) return false;
    if (x.layout() != y.layout()) return false;
    if (x.layout() != at::kStrided) {
        // Sparse tensors are compared as the dense ones they stand for.
        x = x.to_dense();
        y = y.to_dense();
    }
    if (x.equal(y)) return true;
    if (x.is_floating_point() || x.is_complex())
        return at::isclose(x, y, 0.0, 0.0, /*equal_nan=*/true).all().item<bool>();
    return false;
}

// Splits the tensors to load into those that share no memory with
// another one and whose own elements do not overlap, and the rest.
void split_sharing(const std::vector<LoadedTensor> &loaded, std::vector<LoadedTensor> &plain,
                   std::vector<LoadedTensor> &sharing) {
    std::map<const void *, int64_t> users;
    // What two tensors have in common when they share memory: the storage
    // of a strided tensor; a sparse one is known by itself only.
    auto memory_of = [](const at::Tensor &t) -> const void * {
        if (t.layout() == at::kStrided && t.has_storage()) return t.storage().unsafeGetStorageImpl();
        return t.unsafeGetTensorImpl();
    };
    for (const auto &t : loaded) users[memory_of(t.own)]++;
    for (const auto &t : loaded) {
        bool strided = t.own.layout() == at::kStrided;
        bool alone = users[memory_of(t.own)] == 1;
        bool dense = !strided || at::has_internal_overlap(t.own) == at::MemOverlap::No || t.own.numel() <= 1;
        // A lazily conjugated or negated view reads its memory otherwise
        // than it is stored: it is read back too.
        bool as_stored = !strided || (!t.own.is_conj() && !t.own.is_neg());
        (alone && dense && as_stored ? plain : sharing).push_back(t);
    }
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

// PyTorch's Module.to(dtype): the floating point and complex parameters and
// buffers, and their gradients, become dtype; an integer or Bool tensor (a
// count, an index, a mask) stays as it is. upstream's C++ to(dtype) converts
// every tensor and leaves the gradients (#4159).
void module_to_dtype(torch::nn::Module &m, at::ScalarType dtype) {
    if (!c10::isFloatingType(dtype) && !c10::isComplexType(dtype))
        throw ArgumentError{std::string("to_dtype takes a floating point or complex element type, not ") +
                            c10::toString(dtype)};
    torch::NoGradGuard no_grad;
    // set_data keeps the tensors themselves, as PyTorch does for a parameter
    // and its gradient: an optimizer and a handle that hold one see the
    // converted values.
    auto convert = [&](at::Tensor t) {
        if (!t.defined() || t.scalar_type() == dtype) return;
        if (t.is_floating_point() || t.is_complex()) t.set_data(t.to(dtype));
    };
    for (const auto &p : m.parameters(/*recurse=*/true)) {
        convert(p);
        if (p.defined()) convert(p.grad());
    }
    for (const auto &b : m.buffers(/*recurse=*/true)) convert(b);
    // What upstream's recurrent modules add to their own to(dtype): cuDNN
    // reads the weights from one block of memory. The module may be one.
    auto flatten = [](torch::nn::Module &part) {
        if (auto *lstm = part.as<torch::nn::LSTMImpl>()) lstm->flatten_parameters();
        if (auto *gru = part.as<torch::nn::GRUImpl>()) gru->flatten_parameters();
        if (auto *rnn = part.as<torch::nn::RNNImpl>()) rnn->flatten_parameters();
    };
    m.apply(flatten);
}

// upstream's to(device) moves the parameters and buffers and leaves the
// gradients where they were; PyTorch moves both.
void module_to_device(torch::nn::Module &m, const c10::Device &device) {
    m.to(device);
    torch::NoGradGuard no_grad;
    for (const auto &p : m.parameters(/*recurse=*/true)) {
        at::Tensor grad = p.defined() ? p.grad() : at::Tensor();
        if (grad.defined() && grad.device() != p.device()) grad.set_data(grad.to(p.device()));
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
                                          int32_t every_name, char **names, IronMlTensor ***out,
                                          int64_t *count, char **message) {
    if (names) *names = nullptr;
    std::vector<std::pair<std::string, at::Tensor>> items;
    IronMlStatus st = checked(message, [&] {
        require_module(m);
        if (!names) throw ArgumentError{"no output slot"};
        auto dict = buffers ? m->module->named_buffers(recurse != 0)
                            : m->module->named_parameters(recurse != 0);
        // A tensor registered under two names (a tied weight, or a
        // submodule registered under two parents) is listed once, under
        // the first of its names in LibTorch's order, as PyTorch's
        // named_parameters and named_buffers list it (#2839). LibTorch's
        // C++ Module lists it under each name, and an optimizer made from
        // that list steps it once for each. every_name lists every name,
        // for a lookup by name; save and load go through every name too.
        std::set<const c10::TensorImpl *> seen;
        for (const auto &item : dict) {
            if (!every_name && !seen.insert(item.value().unsafeGetTensorImpl()).second) continue;
            items.emplace_back(item.key(), item.value());
        }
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
        if (has_dtype) module_to_dtype(*m->module, dtype_of(dtype));
        if (has_device) module_to_device(*m->module, device_of(device_type, device_index));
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
        // Compare the whole module with the archive first, so that a load
        // that is refused has changed nothing.
        ArchiveDifferences differences;
        std::vector<LoadedTensor> loaded;
        match_module(*m->module, a->archive, "", differences, loaded);
        if (differences.count > 0)
            throw ArgumentError{"the archive does not match the module: " + differences.text()};
        torch::NoGradGuard no_grad;
        // Tensors of the module that share memory (one tensor under two
        // names, views of one tensor, a tensor whose own elements may
        // overlap) are written first and read back: when they do not all
        // hold the archive's values afterwards, they are put back as
        // they were and the load is refused.
        std::vector<LoadedTensor> plain, sharing;
        split_sharing(loaded, plain, sharing);
        if (!sharing.empty()) {
            std::vector<at::Tensor> before;
            for (auto &t : sharing) before.push_back(t.own.clone());
            std::string wrong;
            try {
                for (auto &t : sharing) t.own.copy_(t.read);
                for (auto &t : sharing) {
                    if (same_values(t.own, t.read)) continue;
                    if (!wrong.empty()) wrong += ", ";
                    wrong += t.name;
                }
            } catch (const c10::Error &e) {
                wrong = e.what_without_backtrace();
            }
            if (!wrong.empty()) {
                for (size_t i = 0; i < sharing.size(); i++) sharing[i].own.copy_(before[i]);
                throw ArgumentError{"the archive does not match the module: the tensors that share "
                                    "memory in the module cannot all hold the archive's values: " + wrong};
            }
        }
        // The rest is written and then everything is read back. Nothing
        // known fails here (the sizes, the element types, the layouts
        // and what copy_ refuses were compared, and what shares memory
        // was tried above). What could: a device that fails during the
        // copy, and tensors over the same bytes that do not show it (two
        // maps of one file). The module then holds a part of the archive,
        // and the error says so.
        size_t copied = 0;
        std::string wrong;
        try {
            for (auto &t : plain) {
                t.own.copy_(t.read);
                copied++;
            }
            for (auto &t : loaded) {
                if (same_values(t.own, t.read)) continue;
                if (!wrong.empty()) wrong += ", ";
                wrong += t.name;
            }
        } catch (const c10::Error &e) {
            wrong = (copied < plain.size() ? plain[copied].name + ": " : std::string()) +
                    std::string(e.what_without_backtrace());
        }
        if (!wrong.empty())
            throw ArgumentError{"the load failed after the module was written, and the module now holds a part "
                                "of the archive: these tensors do not hold the archive's values: " + wrong};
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
