// iron_ml_function.cpp -- Iron callbacks inside autograd: tensor hooks
// (upstream Tensor::register_hook) and custom functions (upstream
// torch::autograd::Function<T>), for stdlib/ml_autograd.iron.
//
// A callback the bridge keeps (a hook, a custom backward) is a Kept: the
// Iron side's function pointer, context and release. The last owner of a
// Kept releases the context, wherever that happens: LibTorch frees an
// autograd node on whichever thread drops the last reference to it, so
// the Iron side gives only thread-safe closures here.
//
// A callback that fails reports its error with iron_ml_callback_fail and
// returns -1. The trampoline then throws a CallbackError, after the Iron
// code has returned, so no C++ exception crosses Iron frames. LibTorch's
// engine keeps it and rethrows it where backward was called, and the
// entry point's guard reports the callback's own status and message.

#include "iron_ml_bridge_internal.h"

#include <algorithm>

using namespace iron_ml;
using torch::autograd::AutogradContext;
using torch::autograd::variable_list;

// One call of a custom function's forward or backward.
struct IronMlFunctionCall {
    AutogradContext *ctx = nullptr;
    bool backward = false;
    std::vector<at::Tensor> inputs;
    std::vector<at::Tensor> results;
    bool has_results = false;
};

namespace {

struct Failure {
    bool set = false;
    IronMlStatus code = IRON_ML_OK;
    std::string text;
};

thread_local Failure t_failure;

// The calls whose context is valid on this thread now, innermost last.
thread_local std::vector<IronMlFunctionCall *> t_calls;

struct Kept {
    IronMlCallbackFn fn;
    void *ctx;
    IronMlReleaseFn release;
    Kept(IronMlCallbackFn f, void *c, IronMlReleaseFn r) : fn(f), ctx(c), release(r) {}
    Kept(const Kept &) = delete;
    Kept &operator=(const Kept &) = delete;
    ~Kept() {
        if (release) release(ctx);
    }
};

// Calls fn and turns a failure into a CallbackError: one fn reported,
// whatever it returned, or a -1 without a report.
int64_t run(IronMlCallbackFn fn, void *ctx, int64_t arg, const char *what) {
    t_failure = Failure{};
    int64_t r = fn(ctx, arg);
    if (r != -1 && !t_failure.set) return r;
    Failure f = std::move(t_failure);
    t_failure = Failure{};
    if (!f.set) throw CallbackError(IRON_ML_ERR_BACKEND, std::string(what) + " failed");
    throw CallbackError(f.code, f.text);
}

struct CallScope {
    explicit CallScope(IronMlFunctionCall *c) { t_calls.push_back(c); }
    ~CallScope() { t_calls.pop_back(); }
    CallScope(const CallScope &) = delete;
    CallScope &operator=(const CallScope &) = delete;
};

IronMlFunctionCall *live(IronMlFunctionCall *c) {
    if (!c || std::find(t_calls.begin(), t_calls.end(), c) == t_calls.end())
        throw ArgumentError{"the autograd context is used outside the forward or backward call it was "
                            "given to"};
    return c;
}

std::vector<at::Tensor> defined_list(IronMlTensor *const *items, int64_t n) {
    if (n < 0 || (n > 0 && !items)) throw ArgumentError{"no tensors given"};
    std::vector<at::Tensor> v;
    v.reserve(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; i++) {
        if (!items[i] || !items[i]->tensor.defined()) throw ArgumentError{"a tensor is undefined"};
        v.push_back(items[i]->tensor);
    }
    return v;
}

// The custom backward on its node: released with the node.
struct KeptBackward : torch::CustomClassHolder {
    std::shared_ptr<Kept> kept;
    int64_t inputs = 0;
};

// What apply hands forward besides the tensors; one non-tensor argument,
// so backward's gradients start with one undefined entry for it.
struct ApplyArgs {
    IronMlCallbackFn forward;
    void *fwd_ctx;
    std::shared_ptr<Kept> backward;
};

const char *const kBackwardKey = "iron.backward";

// User keys of saved_data live under their own prefix, apart from the
// bridge's.
std::string user_key(const char *key, int64_t len) {
    if (len < 0 || (len > 0 && !key)) throw ArgumentError{"no key given"};
    return "user." + std::string(key, static_cast<size_t>(len));
}

struct IronFunction : torch::autograd::Function<IronFunction> {
    static variable_list forward(AutogradContext *ctx, ApplyArgs *args, at::TensorList inputs) {
        auto kb = c10::make_intrusive<KeptBackward>();
        kb->kept = args->backward;
        kb->inputs = static_cast<int64_t>(inputs.size());
        ctx->saved_data[kBackwardKey] = c10::IValue::make_capsule(kb);
        IronMlFunctionCall call;
        call.ctx = ctx;
        call.inputs = inputs.vec();
        {
            CallScope scope(&call);
            run(args->forward, args->fwd_ctx, static_cast<int64_t>(reinterpret_cast<intptr_t>(&call)),
                "the custom function's forward");
        }
        if (!call.has_results)
            throw CallbackError(IRON_ML_ERR_ARGUMENT, "the custom function's forward set no results");
        return call.results;
    }

    static variable_list backward(AutogradContext *ctx, variable_list grads) {
        auto holder = ctx->saved_data[kBackwardKey].toCapsule();
        auto *kb = static_cast<KeptBackward *>(holder.get());
        IronMlFunctionCall call;
        call.ctx = ctx;
        call.backward = true;
        call.inputs = std::move(grads);
        {
            CallScope scope(&call);
            run(kb->kept->fn, kb->kept->ctx, static_cast<int64_t>(reinterpret_cast<intptr_t>(&call)),
                "the custom function's backward");
        }
        if (!call.has_results)
            throw CallbackError(IRON_ML_ERR_ARGUMENT, "the custom function's backward set no gradients");
        if (static_cast<int64_t>(call.results.size()) != kb->inputs)
            throw CallbackError(IRON_ML_ERR_ARGUMENT,
                                "the custom function's backward returned " +
                                    std::to_string(call.results.size()) + " gradients for " +
                                    std::to_string(kb->inputs) + " inputs");
        variable_list out;
        out.reserve(call.results.size() + 1);
        out.emplace_back();  // ApplyArgs is not a tensor
        for (auto &g : call.results) out.push_back(std::move(g));
        return out;
    }
};

IronMlStatus list_out(IronMlTensor ***out, int64_t *count, char **message,
                      const std::function<std::vector<at::Tensor>()> &make) {
    int64_t n = 0;
    IronMlStatus st = produce_list(out, &n, message, make);
    if (st == IRON_ML_OK) {
        // An undefined tensor (no gradient) is NULL.
        for (int64_t i = 0; i < n; i++) {
            IronMlTensor *h = (*out)[i];
            if (h && !h->tensor.defined()) {
                delete_handle(h);
                (*out)[i] = nullptr;
            }
        }
    }
    if (count) *count = n;
    return st;
}

}  // namespace

extern "C" {

void iron_ml_callback_fail(int32_t code, const char *text, int64_t len) {
    t_failure.set = true;
    t_failure.code = code == IRON_ML_OK ? IRON_ML_ERR_BACKEND : code;
    t_failure.text = (text && len > 0) ? std::string(text, static_cast<size_t>(len)) : std::string();
}

IronMlStatus iron_ml_tensor_register_hook(IronMlTensor *t, IronMlCallbackFn fn, void *ctx,
                                          IronMlReleaseFn release, int64_t *id, char **message) {
    if (id) *id = -1;
    // Owned from here on, so a failure below releases it.
    std::shared_ptr<Kept> kept;
    try {
        kept = std::make_shared<Kept>(fn, ctx, release);
    } catch (...) {
        if (release) release(ctx);
        return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    }
    return produce_value(id, message, [&]() -> int64_t {
        if (!t || !t->tensor.defined()) throw ArgumentError{"the receiver is undefined"};
        if (!fn) throw ArgumentError{"no hook given"};
        auto hook = [kept](const at::Tensor &grad) -> at::Tensor {
            // The hook may remove itself, which frees this lambda: keep
            // what it uses on the stack.
            std::shared_ptr<Kept> k = kept;
            // The callback borrows the handle and may take references of
            // its own, so it goes by count.
            std::unique_ptr<IronMlTensor, void (*)(IronMlTensor *)> g(new_handle(grad),
                                                                      iron_ml_tensor_release);
            int64_t r = run(k->fn, k->ctx, static_cast<int64_t>(reinterpret_cast<intptr_t>(g.get())),
                            "the hook");
            if (r == 0) return at::Tensor();
            IronMlTensor *h = reinterpret_cast<IronMlTensor *>(static_cast<intptr_t>(r));
            at::Tensor out = h->tensor;
            iron_ml_tensor_release(h);
            return out;
        };
        return static_cast<int64_t>(t->tensor.register_hook(std::move(hook)));
    });
}

IronMlStatus iron_ml_tensor_remove_hook(IronMlTensor *t, int64_t id, char **message) {
    return checked(message, [&] {
        if (!t || !t->tensor.defined()) throw ArgumentError{"the receiver is undefined"};
        if (id < 0) throw ArgumentError{"no hook " + std::to_string(id)};
        t->tensor.remove_hook(static_cast<unsigned>(id));
    });
}

IronMlStatus iron_ml_function_apply(IronMlCallbackFn forward, void *fwd_ctx, IronMlCallbackFn backward,
                                    void *bwd_ctx, IronMlReleaseFn bwd_release,
                                    IronMlTensor *const *inputs, int64_t n, IronMlTensor ***out,
                                    int64_t *count, char **message) {
    std::shared_ptr<Kept> kept;
    try {
        kept = std::make_shared<Kept>(backward, bwd_ctx, bwd_release);
    } catch (...) {
        if (bwd_release) bwd_release(bwd_ctx);
        if (out) *out = nullptr;
        if (count) *count = 0;
        return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    }
    return list_out(out, count, message, [&] {
        if (!forward || !backward) throw ArgumentError{"no forward or backward given"};
        std::vector<at::Tensor> in = defined_list(inputs, n);
        ApplyArgs args{forward, fwd_ctx, kept};
        kept.reset();  // the node holds it now, if forward got that far
        return IronFunction::apply(&args, at::TensorList(in));
    });
}

IronMlStatus iron_ml_call_inputs(IronMlFunctionCall *c, IronMlTensor ***out, int64_t *count,
                                 char **message) {
    return list_out(out, count, message, [&] { return live(c)->inputs; });
}

IronMlStatus iron_ml_call_set_results(IronMlFunctionCall *c, IronMlTensor *const *items, int64_t n,
                                      char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = live(c);
        if (n < 0 || (n > 0 && !items)) throw ArgumentError{"no results given"};
        std::vector<at::Tensor> v;
        for (int64_t i = 0; i < n; i++) {
            if (!items[i]) {
                if (!call->backward) throw ArgumentError{"a forward result is missing"};
                v.emplace_back();
            } else {
                v.push_back(items[i]->tensor);
            }
        }
        call->results = std::move(v);
        call->has_results = true;
    });
}

IronMlStatus iron_ml_call_save_for_backward(IronMlFunctionCall *c, IronMlTensor *const *items,
                                            int64_t n, char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = live(c);
        if (call->backward) throw ArgumentError{"save_for_backward is for forward"};
        call->ctx->save_for_backward(defined_list(items, n));
    });
}

IronMlStatus iron_ml_call_saved(IronMlFunctionCall *c, IronMlTensor ***out, int64_t *count,
                                char **message) {
    return list_out(out, count, message, [&] {
        IronMlFunctionCall *call = live(c);
        if (!call->backward) throw ArgumentError{"saved tensors are read in backward"};
        return call->ctx->get_saved_variables();
    });
}

IronMlStatus iron_ml_call_mark_dirty(IronMlFunctionCall *c, IronMlTensor *const *items, int64_t n,
                                     char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = live(c);
        if (call->backward) throw ArgumentError{"mark_dirty is for forward"};
        call->ctx->mark_dirty(defined_list(items, n));
    });
}

IronMlStatus iron_ml_call_mark_non_differentiable(IronMlFunctionCall *c, IronMlTensor *const *items,
                                                  int64_t n, char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = live(c);
        if (call->backward) throw ArgumentError{"mark_non_differentiable is for forward"};
        call->ctx->mark_non_differentiable(defined_list(items, n));
    });
}

IronMlStatus iron_ml_call_set_materialize_grads(IronMlFunctionCall *c, int32_t on, char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = live(c);
        if (call->backward) throw ArgumentError{"set_materialize_grads is for forward"};
        call->ctx->set_materialize_grads(on != 0);
    });
}

IronMlStatus iron_ml_call_needs_input_grad(IronMlFunctionCall *c, int64_t i, int32_t *out,
                                           char **message) {
    return produce_value(out, message, [&]() -> int32_t {
        IronMlFunctionCall *call = live(c);
        if (!call->backward) throw ArgumentError{"needs_input_grad is for backward"};
        auto holder = call->ctx->saved_data[kBackwardKey].toCapsule();
        int64_t n = static_cast<KeptBackward *>(holder.get())->inputs;
        if (i < 0 || i >= n)
            throw ArgumentError{"input " + std::to_string(i) + " of " + std::to_string(n)};
        return call->ctx->needs_input_grad(static_cast<size_t>(i)) ? 1 : 0;
    });
}

IronMlStatus iron_ml_call_set_data(IronMlFunctionCall *c, const char *key, int64_t key_len, int32_t kind,
                                   int64_t i, double f, const char *s, int64_t s_len, char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = live(c);
        std::string k = user_key(key, key_len);
        switch (kind) {
            case IRON_ML_DATA_INT: call->ctx->saved_data[k] = c10::IValue(i); break;
            case IRON_ML_DATA_FLOAT: call->ctx->saved_data[k] = c10::IValue(f); break;
            case IRON_ML_DATA_BOOL: call->ctx->saved_data[k] = c10::IValue(i != 0); break;
            case IRON_ML_DATA_STRING:
                if (s_len < 0 || (s_len > 0 && !s)) throw ArgumentError{"no string given"};
                call->ctx->saved_data[k] = c10::IValue(std::string(s, static_cast<size_t>(s_len)));
                break;
            default: throw ArgumentError{"unknown value kind " + std::to_string(kind)};
        }
    });
}

IronMlStatus iron_ml_call_data(IronMlFunctionCall *c, const char *key, int64_t key_len, int32_t want,
                               int32_t *kind, int64_t *i, double *f, char **s, int64_t *s_len,
                               char **message) {
    if (kind) *kind = IRON_ML_DATA_NONE;
    if (s) *s = nullptr;
    if (s_len) *s_len = 0;
    std::string text;
    int32_t found = IRON_ML_DATA_NONE;
    IronMlStatus st = checked(message, [&] {
        IronMlFunctionCall *call = live(c);
        if (!kind || !i || !f || !s || !s_len) throw ArgumentError{"no output slot"};
        auto it = call->ctx->saved_data.find(user_key(key, key_len));
        if (it == call->ctx->saved_data.end()) return;
        const c10::IValue &v = it->second;
        if (want == IRON_ML_DATA_INT && v.isInt()) {
            *i = v.toInt();
            found = want;
        } else if (want == IRON_ML_DATA_FLOAT && v.isDouble()) {
            *f = v.toDouble();
            found = want;
        } else if (want == IRON_ML_DATA_BOOL && v.isBool()) {
            *i = v.toBool() ? 1 : 0;
            found = want;
        } else if (want == IRON_ML_DATA_STRING && v.isString()) {
            text = v.toStringRef();
            found = want;
        }
    });
    if (st != IRON_ML_OK) return st;
    if (found == IRON_ML_DATA_STRING) {
        *s = copy_message(text);
        if (!*s) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
        *s_len = static_cast<int64_t>(text.size());
    }
    *kind = found;
    return st;
}

}  // extern "C"
