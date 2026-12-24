// iron_ml_jit.cpp -- TorchScript in the ml bridge (stdlib/ml_jit.iron):
// c10::IValue, the value a TorchScript method takes and returns, and
// torch::jit::Module, a module loaded from a file torch.jit.save wrote in
// Python (or Module::save in C++). The C declarations are in
// iron_ml_abi.h; every fallible entry runs through `checked` like the rest
// of the bridge.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <caffe2/serialize/inline_container.h>
#include <torch/csrc/jit/python/update_graph_executor_opt.h>
#include <torch/csrc/jit/serialization/export.h>
#include <torch/csrc/jit/serialization/import_read.h>
#include <torch/csrc/jit/serialization/pickle.h>
#include <torch/csrc/jit/serialization/storage_context.h>
#include <torch/script.h>

#include <fstream>
#include <sstream>
#include <unordered_map>

struct IronMlIValue {
    std::atomic<int64_t> refs{1};
    c10::IValue value;
    explicit IronMlIValue(c10::IValue v) : value(std::move(v)) {}
};

// A copy of upstream's Module, which is a reference to the module object:
// every handle made from one module (named_children, a copy) changes the
// same object.
struct IronMlScriptModule {
    std::atomic<int64_t> refs{1};
    torch::jit::Module module;
    explicit IronMlScriptModule(torch::jit::Module m) : module(std::move(m)) {}
};

namespace iron_ml {
namespace {

using OwnedValue = std::unique_ptr<IronMlIValue>;
using OwnedScript = std::unique_ptr<IronMlScriptModule>;

const IronMlIValue *require_value(const IronMlIValue *v, const char *what) {
    if (!v) throw ArgumentError{std::string(what) + " is not a value"};
    return v;
}

IronMlScriptModule *require_script(IronMlScriptModule *m) {
    if (!m) throw ArgumentError{"the module is not a TorchScript module"};
    return m;
}

std::string name_of(const char *name, int64_t len, const char *what) {
    check_buffer(name, len);
    if (len == 0) throw ArgumentError{std::string(what) + " is empty"};
    return std::string(name, static_cast<size_t>(len));
}

int32_t kind_of(const c10::IValue &v) {
    if (v.isNone()) return IRON_ML_IVALUE_NONE;
    if (v.isBool()) return IRON_ML_IVALUE_BOOL;
    if (v.isInt()) return IRON_ML_IVALUE_INT;
    if (v.isDouble()) return IRON_ML_IVALUE_DOUBLE;
    if (v.isString()) return IRON_ML_IVALUE_STRING;
    if (v.isTensor()) return IRON_ML_IVALUE_TENSOR;
    if (v.isTuple()) return IRON_ML_IVALUE_TUPLE;
    if (v.isList()) return IRON_ML_IVALUE_LIST;
    if (v.isGenericDict()) return IRON_ML_IVALUE_DICT;
    return IRON_ML_IVALUE_OTHER;
}

const char *kind_name(int32_t kind) {
    switch (kind) {
        case IRON_ML_IVALUE_NONE: return "None";
        case IRON_ML_IVALUE_BOOL: return "Bool";
        case IRON_ML_IVALUE_INT: return "Int";
        case IRON_ML_IVALUE_DOUBLE: return "Double";
        case IRON_ML_IVALUE_STRING: return "String";
        case IRON_ML_IVALUE_TENSOR: return "Tensor";
        case IRON_ML_IVALUE_TUPLE: return "Tuple";
        case IRON_ML_IVALUE_LIST: return "List";
        case IRON_ML_IVALUE_DICT: return "Dict";
        default: return "value of another kind";
    }
}

// The TorchScript type of a list element or a dict key or value: a tensor
// is a Tensor, whatever its sizes (upstream unshapedType), so a list of
// tensors of different sizes is a List[Tensor]. Items of no common type
// are Any, as torch.load makes a Python list or dict (any_ok); dict keys
// must have one.
c10::TypePtr unified_type(const std::vector<c10::IValue> &items, const char *what, bool any_ok) {
    std::vector<c10::TypePtr> types;
    types.reserve(items.size());
    for (const auto &v : items) types.push_back(c10::unshapedType(v.type()));
    std::ostringstream why;
    auto t = c10::unifyTypeList(types, why);
    if (!t && any_ok) return c10::AnyType::get();
    if (!t) throw ArgumentError{std::string("the ") + what + " have no common type: " + why.str()};
    return *t;
}

std::vector<c10::IValue> values_of(IronMlIValue *const *items, int64_t n, const char *what) {
    if (n < 0 || (n > 0 && !items)) throw ArgumentError{std::string("no ") + what + " given"};
    std::vector<c10::IValue> out;
    out.reserve(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; i++) {
        if (!items[i]) throw ArgumentError{std::string(what) + " " + std::to_string(i) + " is not a value"};
        out.push_back(items[i]->value);
    }
    return out;
}

// An allocated array of new handles for values, the caller's.
IronMlIValue **value_array(const std::vector<c10::IValue> &values) {
    std::vector<OwnedValue> made;
    made.reserve(values.size());
    for (const auto &v : values) made.emplace_back(new IronMlIValue(v));
    auto **items = static_cast<IronMlIValue **>(std::malloc(sizeof(IronMlIValue *) * (made.size() + 1)));
    if (!items) throw std::bad_alloc();
    for (size_t i = 0; i < made.size(); i++) items[i] = made[i].release();
    return items;
}

// torch.save wrote the file in its legacy format (_use_new_zipfile_serialization
// =False, or a PyTorch before 1.6): a pickle stream, which starts with the
// PROTO opcode, where the zip format starts with a local file header.
void refuse_legacy_pickle(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    unsigned char head[2] = {0, 0};
    if (!in.read(reinterpret_cast<char *>(head), 2)) return;
    if (head[0] == 0x80 && head[1] >= 2 && head[1] <= 5)
        throw ArgumentError{path + " was written by torch.save in its legacy format "
                                   "(_use_new_zipfile_serialization=False, or PyTorch before 1.6), which "
                                   "LibTorch does not read: save it again with torch.save's default"};
}

// v with every tensor on device, a storage moved once however many tensors
// view it (moved maps a CPU storage to its copy): what torch.load's
// map_location does, where upstream's unpickler moves each tensor by itself
// and two views of one storage stop sharing it.
c10::IValue moved_to(const c10::IValue &v, const c10::Device &device,
                     std::unordered_map<const c10::StorageImpl *, c10::Storage> &moved) {
    if (v.isTensor()) {
        const at::Tensor &t = v.toTensor();
        if (!t.defined() || t.device() == device) return v;
        if (t.layout() != c10::kStrided || !t.has_storage() || t.is_quantized()) return t.to(device);
        const c10::Storage &from = t.storage();
        auto found = moved.find(from.unsafeGetStorageImpl());
        if (found == moved.end()) {
            at::Tensor bytes = at::empty({0}, at::TensorOptions().dtype(at::kByte).device(t.device()))
                                   .set_(from, 0, {static_cast<int64_t>(from.nbytes())}, {1});
            found = moved.emplace(from.unsafeGetStorageImpl(), bytes.to(device).storage()).first;
        }
        at::Tensor out = at::empty({0}, t.options().device(device))
                             .set_(found->second, t.storage_offset(), t.sizes(), t.strides());
        if (t.requires_grad()) out.requires_grad_(true);
        return out;
    }
    if (v.isTuple()) {
        std::vector<c10::IValue> items;
        for (const auto &x : v.toTupleRef().elements()) items.push_back(moved_to(x, device, moved));
        return c10::ivalue::Tuple::create(std::move(items));
    }
    if (v.isList()) {
        c10::List<c10::IValue> list = v.toList();
        for (size_t i = 0; i < list.size(); i++) list.set(i, moved_to(list.get(i), device, moved));
        return list;
    }
    if (v.isGenericDict()) {
        c10::impl::GenericDict dict = v.toGenericDict();
        for (auto &e : dict) e.setValue(moved_to(e.value(), device, moved));
        return dict;
    }
    return v;
}

}  // namespace
}  // namespace iron_ml

using namespace iron_ml;

extern "C" {

// ── Values ──────────────────────────────────────────────────────────────────

IronMlStatus iron_ml_ivalue_new(int32_t kind, int64_t i, double f, const char *s, int64_t s_len,
                                const IronMlTensor *t, IronMlIValue **out, char **message) {
    if (out) *out = nullptr;
    OwnedValue made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        switch (kind) {
            case IRON_ML_IVALUE_NONE: made.reset(new IronMlIValue(c10::IValue())); break;
            case IRON_ML_IVALUE_BOOL: made.reset(new IronMlIValue(c10::IValue(i != 0))); break;
            case IRON_ML_IVALUE_INT: made.reset(new IronMlIValue(c10::IValue(i))); break;
            case IRON_ML_IVALUE_DOUBLE: made.reset(new IronMlIValue(c10::IValue(f))); break;
            case IRON_ML_IVALUE_STRING:
                check_buffer(s, s_len);
                made.reset(new IronMlIValue(c10::IValue(std::string(s ? s : "", static_cast<size_t>(s_len)))));
                break;
            case IRON_ML_IVALUE_TENSOR:
                if (!t) throw ArgumentError{"the value is not a tensor"};
                made.reset(new IronMlIValue(c10::IValue(t->tensor)));
                break;
            default: throw ArgumentError{"value kind " + std::to_string(kind) + " is not a plain value"};
        }
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_ivalue_new_sequence(int32_t kind, IronMlIValue *const *items, int64_t n,
                                         IronMlIValue **out, char **message) {
    if (out) *out = nullptr;
    OwnedValue made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        std::vector<c10::IValue> values = values_of(items, n, "element");
        if (kind == IRON_ML_IVALUE_TUPLE) {
            made.reset(new IronMlIValue(c10::IValue(c10::ivalue::Tuple::create(std::move(values)))));
        } else if (kind == IRON_ML_IVALUE_LIST) {
            c10::TypePtr element = values.empty() ? c10::TensorType::get() : unified_type(values, "list elements", true);
            c10::impl::GenericList list(element);
            list.reserve(values.size());
            for (auto &v : values) list.push_back(std::move(v));
            made.reset(new IronMlIValue(c10::IValue(std::move(list))));
        } else {
            throw ArgumentError{"value kind " + std::to_string(kind) + " is not a tuple or a list"};
        }
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_ivalue_new_dict(IronMlIValue *const *keys, IronMlIValue *const *values, int64_t n,
                                     IronMlIValue **out, char **message) {
    if (out) *out = nullptr;
    OwnedValue made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        std::vector<c10::IValue> ks = values_of(keys, n, "key");
        std::vector<c10::IValue> vs = values_of(values, n, "value");
        c10::TypePtr kt = ks.empty() ? c10::StringType::get() : unified_type(ks, "keys", false);
        c10::TypePtr vt = vs.empty() ? c10::TensorType::get() : unified_type(vs, "values", true);
        // The key types upstream's dicts hash (c10::Dict).
        auto k = kt->kind();
        if (k != c10::TypeKind::StringType && k != c10::TypeKind::IntType && k != c10::TypeKind::FloatType &&
            k != c10::TypeKind::BoolType && k != c10::TypeKind::TensorType && k != c10::TypeKind::ComplexType)
            throw ArgumentError{"a dict key is a string, an int, a float, a Bool or a tensor, not " +
                                kt->annotation_str()};
        c10::impl::GenericDict dict(kt, vt);
        dict.reserve(ks.size());
        for (size_t i = 0; i < ks.size(); i++) {
            if (!dict.insert(ks[i], vs[i]).second) {
                std::ostringstream os;
                os << ks[i];
                throw ArgumentError{"the key " + os.str() + " is given twice"};
            }
        }
        made.reset(new IronMlIValue(c10::IValue(std::move(dict))));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_ivalue_release(IronMlIValue *v) {
    if (v && v->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete v;
}

int32_t iron_ml_ivalue_kind(const IronMlIValue *v) {
    return v ? kind_of(v->value) : IRON_ML_IVALUE_OTHER;
}

char *iron_ml_ivalue_describe(const IronMlIValue *v, int32_t what) {
    try {
        if (!v) return nullptr;
        switch (what) {
            case 0: return copy_message(v->value.tagKind());
            case 1: {
                std::ostringstream os;
                os << v->value;
                return copy_message(os.str());
            }
            case 2: return copy_message(v->value.type()->annotation_str());
            default: return nullptr;
        }
    } catch (...) {
        return nullptr;
    }
}

IronMlStatus iron_ml_ivalue_scalar(const IronMlIValue *v, int32_t want, int64_t *i, double *f, char **s,
                                   char **message) {
    if (s) *s = nullptr;
    int64_t iv = 0;
    double fv = 0.0;
    std::string sv;
    IronMlStatus st = checked(message, [&] {
        require_value(v, "the receiver");
        if (!i || !f || !s) throw ArgumentError{"no output slot"};
        int32_t kind = kind_of(v->value);
        TORCH_CHECK_TYPE(kind == want, "the value is a ", v->value.tagKind(), ", not a ", kind_name(want));
        switch (kind) {
            case IRON_ML_IVALUE_BOOL: iv = v->value.toBool() ? 1 : 0; break;
            case IRON_ML_IVALUE_INT: iv = v->value.toInt(); break;
            case IRON_ML_IVALUE_DOUBLE: fv = v->value.toDouble(); break;
            case IRON_ML_IVALUE_STRING: sv = v->value.toStringRef(); break;
            default: throw ArgumentError{std::string("a ") + kind_name(want) + " is not a number, Bool or string"};
        }
    });
    if (st == IRON_ML_OK) {
        *i = iv;
        *f = fv;
        if (want == IRON_ML_IVALUE_STRING) *s = copy_message(sv);
    }
    return st;
}

IronMlStatus iron_ml_ivalue_tensor(const IronMlIValue *v, IronMlTensor **out, char **message) {
    return produce(out, message, [&] {
        require_value(v, "the receiver");
        TORCH_CHECK_TYPE(v->value.isTensor(), "the value is a ", v->value.tagKind(), ", not a Tensor");
        return v->value.toTensor();
    });
}

IronMlStatus iron_ml_ivalue_elements(const IronMlIValue *v, IronMlIValue ***out, int64_t *count,
                                     char **message) {
    if (out) *out = nullptr;
    if (count) *count = 0;
    IronMlIValue **items = nullptr;
    int64_t n = 0;
    IronMlStatus st = checked(message, [&] {
        require_value(v, "the receiver");
        if (!out || !count) throw ArgumentError{"no output slot"};
        std::vector<c10::IValue> values;
        if (v->value.isTuple()) {
            const auto &e = v->value.toTupleRef().elements();
            values.assign(e.begin(), e.end());
        } else if (v->value.isList()) {
            for (const auto &e : v->value.toListRef()) values.push_back(e);
        } else {
            TORCH_CHECK_TYPE(false, "the value is a ", v->value.tagKind(), ", not a Tuple or a List");
        }
        n = static_cast<int64_t>(values.size());
        items = value_array(values);
    });
    if (st == IRON_ML_OK) {
        *out = items;
        *count = n;
    }
    return st;
}

IronMlStatus iron_ml_ivalue_dict_items(const IronMlIValue *v, IronMlIValue ***keys, IronMlIValue ***values,
                                       int64_t *count, char **message) {
    if (keys) *keys = nullptr;
    if (values) *values = nullptr;
    if (count) *count = 0;
    IronMlIValue **ks = nullptr;
    IronMlIValue **vs = nullptr;
    int64_t n = 0;
    IronMlStatus st = checked(message, [&] {
        require_value(v, "the receiver");
        if (!keys || !values || !count) throw ArgumentError{"no output slot"};
        TORCH_CHECK_TYPE(v->value.isGenericDict(), "the value is a ", v->value.tagKind(), ", not a Dict");
        std::vector<c10::IValue> kl, vl;
        for (const auto &entry : v->value.toGenericDict()) {
            kl.push_back(entry.key());
            vl.push_back(entry.value());
        }
        n = static_cast<int64_t>(kl.size());
        ks = value_array(kl);
        try {
            vs = value_array(vl);
        } catch (...) {
            for (int64_t j = 0; j < n; j++) delete ks[j];
            std::free(ks);
            ks = nullptr;
            throw;
        }
    });
    if (st == IRON_ML_OK) {
        *keys = ks;
        *values = vs;
        *count = n;
    }
    return st;
}

void iron_ml_ivalues_free(IronMlIValue **items) { std::free(items); }

// ── Modules ─────────────────────────────────────────────────────────────────

IronMlStatus iron_ml_script_load(const char *path, int64_t path_len, int32_t device_type,
                                 int64_t device_index, IronMlScriptModule **out, char **message) {
    if (out) *out = nullptr;
    OwnedScript made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        std::string p = archive_path(path, path_len);
        std::optional<c10::Device> device;
        if (device_type >= 0) device = device_of(device_type, device_index);
        check_archive_file(p);
        made.reset(new IronMlScriptModule(torch::jit::load(p, device)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_script_release(IronMlScriptModule *m) {
    if (m && m->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete m;
}

IronMlStatus iron_ml_script_run_method(IronMlScriptModule *m, const char *name, int64_t name_len,
                                       IronMlIValue *const *inputs, int64_t n, IronMlIValue **out,
                                       char **message) {
    if (out) *out = nullptr;
    OwnedValue made;
    IronMlStatus st = checked(message, [&] {
        require_script(m);
        if (!out) throw ArgumentError{"no output slot"};
        std::string method = name_of(name, name_len, "the method name");
        std::vector<c10::IValue> stack = values_of(inputs, n, "input");
        // upstream run_method: get_method fails for a name the module
        // does not define, the call for inputs its schema refuses.
        c10::IValue result = m->module.get_method(method)(std::move(stack));
        made.reset(new IronMlIValue(std::move(result)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_script_method_names(IronMlScriptModule *m, char **names, char **message) {
    if (names) *names = nullptr;
    std::string joined;
    IronMlStatus st = checked(message, [&] {
        require_script(m);
        if (!names) throw ArgumentError{"no output slot"};
        for (const auto &method : m->module.get_methods()) {
            joined += method.name();
            joined += '\n';
        }
    });
    if (st == IRON_ML_OK) *names = copy_message(joined);
    return st;
}

IronMlStatus iron_ml_script_attr(IronMlScriptModule *m, const char *name, int64_t name_len, int32_t try_,
                                 IronMlIValue **out, char **message) {
    if (out) *out = nullptr;
    OwnedValue made;
    IronMlStatus st = checked(message, [&] {
        require_script(m);
        if (!out) throw ArgumentError{"no output slot"};
        std::string attr = name_of(name, name_len, "the attribute name");
        bool has = m->module.hasattr(attr);
        if (try_ && !has) return;
        TORCH_CHECK(has, m->module.type()->repr_str(), " does not have an attribute with name '", attr, "'");
        made.reset(new IronMlIValue(m->module.attr(attr)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_script_setattr(IronMlScriptModule *m, const char *name, int64_t name_len,
                                    const IronMlIValue *v, char **message) {
    return checked(message, [&] {
        require_script(m);
        require_value(v, "the value");
        std::string attr = name_of(name, name_len, "the attribute name");
        // upstream setattr adds an attribute the class does not have only
        // to a module being built; a loaded module's class is fixed.
        TORCH_CHECK(m->module.hasattr(attr), m->module.type()->repr_str(),
                    " does not have an attribute with name '", attr, "'");
        m->module.setattr(attr, v->value);
    });
}

IronMlStatus iron_ml_script_named_tensors(IronMlScriptModule *m, int32_t buffers, int32_t recurse,
                                          char **names, IronMlTensor ***out, int64_t *count,
                                          char **message) {
    if (names) *names = nullptr;
    std::string joined;
    IronMlStatus st = produce_list(out, count, message, [&] {
        require_script(m);
        if (!names) throw ArgumentError{"no output slot"};
        std::vector<at::Tensor> tensors;
        auto add = [&](const std::string &n, const at::Tensor &t) {
            joined += n;
            joined += '\n';
            tensors.push_back(t);
        };
        if (buffers) {
            for (const auto &item : m->module.named_buffers(recurse != 0)) add(item.name, item.value);
        } else {
            for (const auto &item : m->module.named_parameters(recurse != 0)) add(item.name, item.value);
        }
        return tensors;
    });
    if (st == IRON_ML_OK) *names = copy_message(joined);
    return st;
}

IronMlStatus iron_ml_script_named_children(IronMlScriptModule *m, int32_t recurse, char **names,
                                           IronMlScriptModule ***out, int64_t *count, char **message) {
    if (names) *names = nullptr;
    if (out) *out = nullptr;
    if (count) *count = 0;
    std::vector<OwnedScript> made;
    std::string joined;
    IronMlStatus st = checked(message, [&] {
        require_script(m);
        if (!names || !out || !count) throw ArgumentError{"no output slot"};
        auto add = [&](const std::string &n, const torch::jit::Module &child) {
            joined += n;
            joined += '\n';
            made.emplace_back(new IronMlScriptModule(child));
        };
        if (recurse) {
            // named_modules starts with the module itself, named "".
            for (const auto &item : m->module.named_modules())
                if (!item.name.empty()) add(item.name, item.value);
        } else {
            for (const auto &item : m->module.named_children()) add(item.name, item.value);
        }
    });
    if (st != IRON_ML_OK) return st;
    auto **items =
        static_cast<IronMlScriptModule **>(std::malloc(sizeof(IronMlScriptModule *) * (made.size() + 1)));
    if (!items) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    for (size_t i = 0; i < made.size(); i++) items[i] = made[i].release();
    *out = items;
    *count = static_cast<int64_t>(made.size());
    *names = copy_message(joined);
    return st;
}

void iron_ml_script_modules_free(IronMlScriptModule **items) { std::free(items); }

IronMlStatus iron_ml_script_train(IronMlScriptModule *m, int32_t on, char **message) {
    return checked(message, [&] {
        require_script(m);
        m->module.train(on != 0);
    });
}

int32_t iron_ml_script_is_training(IronMlScriptModule *m) {
    try {
        return m && m->module.is_training() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

IronMlStatus iron_ml_script_to(IronMlScriptModule *m, int32_t has_device, int32_t device_type,
                               int64_t device_index, int32_t has_dtype, int32_t dtype, char **message) {
    return checked(message, [&] {
        require_script(m);
        if (has_device && has_dtype)
            m->module.to(device_of(device_type, device_index), dtype_of(dtype));
        else if (has_device)
            m->module.to(device_of(device_type, device_index));
        else if (has_dtype)
            m->module.to(dtype_of(dtype));
    });
}

IronMlStatus iron_ml_script_save(IronMlScriptModule *m, const char *path, int64_t path_len,
                                 char **message) {
    return checked(message, [&] {
        require_script(m);
        std::string p = archive_path(path, path_len);
        write_archive_file(p, [&](const ArchiveWriter &writer) { torch::jit::ExportModule(m->module, writer); });
    });
}

IronMlStatus iron_ml_script_transform(IronMlScriptModule *m, int32_t what, IronMlScriptModule **out,
                                      char **message) {
    if (out) *out = nullptr;
    OwnedScript made;
    IronMlStatus st = checked(message, [&] {
        require_script(m);
        if (!out) throw ArgumentError{"no output slot"};
        switch (what) {
            case IRON_ML_SCRIPT_CLONE: made.reset(new IronMlScriptModule(m->module.clone())); break;
            case IRON_ML_SCRIPT_DEEPCOPY: made.reset(new IronMlScriptModule(m->module.deepcopy())); break;
            case IRON_ML_SCRIPT_FREEZE: {
                // upstream freeze works on an in-place clone that shares the
                // receiver's attribute lists, and its optimizations replace
                // entries in them: a scripted LSTM's _flat_weights stop being
                // its parameters, so training the receiver afterwards gives
                // them no gradients (Python's torch.jit.freeze does the same).
                // A deep copy is frozen, and the receiver stays as it was.
                torch::jit::Module copy = m->module.deepcopy();
                made.reset(new IronMlScriptModule(torch::jit::freeze(copy)));
                break;
            }
            case IRON_ML_SCRIPT_OPTIMIZE_FOR_INFERENCE: {
                // upstream optimize_for_inference works on the module it is
                // given; the receiver stays as it was, as in Python, where
                // it freezes a copy first.
                torch::jit::Module copy = m->module.deepcopy();
                made.reset(new IronMlScriptModule(torch::jit::optimize_for_inference(copy)));
                break;
            }
            default: throw ArgumentError{"unknown transform " + std::to_string(what)};
        }
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

char *iron_ml_script_type_name(IronMlScriptModule *m) {
    try {
        if (!m) return nullptr;
        auto name = m->module.type()->name();
        return copy_message(name ? name->qualifiedName() : std::string());
    } catch (...) {
        return nullptr;
    }
}

// ── Files torch.save wrote ───────────────────────────────────────────────────

IronMlStatus iron_ml_pickle_load(const char *path, int64_t path_len, int32_t device_type, int64_t device_index,
                                 IronMlIValue **out, char **message) {
    if (out) *out = nullptr;
    OwnedValue made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        std::string p = archive_path(path, path_len);
        std::optional<c10::Device> device;
        if (device_type >= 0) device = device_of(device_type, device_index);
        refuse_legacy_pickle(p);
        check_archive_file(p);
        // upstream torch::pickle_load reads the bytes the same way, from
        // memory and without a device.
        caffe2::serialize::PyTorchStreamReader reader(p);
        // A storage context, so that tensors which shared a storage when
        // saved share one when loaded, as with torch.load (upstream's
        // pickle_load passes none and loads a storage once per tensor). A
        // device other than the CPU is reached after loading, a storage at
        // a time.
        auto storages = std::make_shared<torch::jit::DeserializationStorageContext>();
        std::optional<c10::Device> load_device = device;
        if (device && !device->is_cpu()) load_device = c10::Device(c10::kCPU);
        c10::IValue v;
        try {
            v = torch::jit::readArchiveAndTensors(
                "data", /*pickle_prefix=*/"", /*tensor_prefix=*/"", /*type_resolver=*/std::nullopt,
                /*obj_loader=*/std::nullopt, load_device, reader, torch::jit::Unpickler::defaultTypeParser,
                storages);
        } catch (const c10::Error &e) {
            // Upstream's unpickler reads collections.OrderedDict as None (it
            // expects one only as a tensor's empty backward hooks), and then
            // fails on the first item put into it.
            if (std::string(e.what()).find("Expected GenericDict but got None") != std::string::npos)
                throw ArgumentError{p + " holds an OrderedDict, as torch.save(model.state_dict()) writes, which "
                                        "LibTorch does not read: save dict(model.state_dict()) instead"};
            throw;
        }
        if (device && !device->is_cpu()) {
            std::unordered_map<const c10::StorageImpl *, c10::Storage> moved;
            v = moved_to(v, *device, moved);
        }
        made.reset(new IronMlIValue(std::move(v)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_pickle_save(const IronMlIValue *v, const char *path, int64_t path_len, char **message) {
    return checked(message, [&] {
        require_value(v, "the value");
        std::string p = archive_path(path, path_len);
        std::vector<char> bytes = torch::pickle_save(v->value);
        // The writer keeps the first failure, and the commit reports it.
        write_archive_file(p, [&](const ArchiveWriter &writer) { writer(bytes.data(), bytes.size()); });
    });
}

int32_t iron_ml_graph_executor_optimize(void) { return torch::jit::getGraphExecutorOptimize() ? 1 : 0; }

void iron_ml_set_graph_executor_optimize(int32_t on) { torch::jit::setGraphExecutorOptimize(on != 0); }

}  // extern "C"
