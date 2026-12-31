// iron_ml_function.cpp -- Iron callbacks inside autograd: tensor hooks
// (upstream Tensor::register_hook), hooks on an autograd node and on a
// leaf after its gradient is accumulated, callbacks queued for the end of
// a backward, and custom functions (upstream torch::autograd::Function<T>),
// for stdlib/ml_autograd.iron.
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

#include <torch/csrc/autograd/engine.h>
#include <torch/csrc/autograd/function_hook.h>
#include <torch/csrc/autograd/variable.h>

#include <algorithm>
#include <mutex>

using namespace iron_ml;
using torch::autograd::AutogradContext;
using torch::autograd::variable_list;

// One call of a custom function's forward or backward, or of a node's hook
// (no ctx then; outputs only for a hook that runs after the node).
struct IronMlFunctionCall {
    AutogradContext *ctx = nullptr;
    bool backward = false;
    std::vector<at::Tensor> inputs;
    std::vector<at::Tensor> outputs;
    std::vector<at::Tensor> results;
    bool has_results = false;
};

struct IronMlNode {
    std::atomic<int64_t> refs{1};
    c10::intrusive_ptr<torch::autograd::Node> node;
    explicit IronMlNode(c10::intrusive_ptr<torch::autograd::Node> n) : node(std::move(n)) {}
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

IronMlFunctionCall *with_context(IronMlFunctionCall *c) {
    IronMlFunctionCall *call = live(c);
    if (!call->ctx) throw ArgumentError{"a node's hook has no autograd context"};
    return call;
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

// The hooks of one kind on one node or leaf, in the order they were
// registered. LibTorch walks its own vectors of hooks while they run, so a
// hook that added or removed one there would change a vector in use: it
// gets one dispatcher, which stays, and the hooks live here. A run calls
// the hooks that were registered when it started.
class HookList {
public:
    int64_t add(std::shared_ptr<Kept> hook) {
        std::lock_guard<std::mutex> lock(mutex_);
        items_.emplace_back(next_, std::move(hook));
        return next_++;
    }
    void remove(int64_t id) {
        std::shared_ptr<Kept> gone;  // released after the lock
        std::lock_guard<std::mutex> lock(mutex_);
        if (id < 0 || id >= next_) throw ArgumentError{"no hook " + std::to_string(id)};
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (it->first != id) continue;
            gone = std::move(it->second);
            items_.erase(it);
            return;
        }
    }
    std::vector<std::shared_ptr<Kept>> now() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::shared_ptr<Kept>> v;
        v.reserve(items_.size());
        for (const auto &item : items_) v.push_back(item.second);
        return v;
    }

private:
    std::mutex mutex_;
    int64_t next_ = 0;
    std::vector<std::pair<int64_t, std::shared_ptr<Kept>>> items_;
};

// What a node's hook returned in place of `was`: as many gradients, each of
// the sizes, element type and device of the one it replaces, and defined
// where that one is (what torch.autograd checks of a Python hook). The
// node, or the next one, reads them without looking again.
variable_list replaced(const variable_list &was, std::vector<at::Tensor> now) {
    if (now.size() != was.size())
        throw CallbackError(IRON_ML_ERR_ARGUMENT, "the node's hook returned " + std::to_string(now.size()) +
                                                      " gradients for " + std::to_string(was.size()));
    for (size_t i = 0; i < now.size(); i++) {
        const std::string which = "the node's hook returned gradient " + std::to_string(i);
        if (now[i].defined() != was[i].defined())
            throw CallbackError(IRON_ML_ERR_ARGUMENT,
                                which + (was[i].defined() ? " as null for a defined one" : " for a null one"));
        if (!now[i].defined()) continue;
        if (now[i].sizes() != was[i].sizes()) {
            std::ostringstream os;
            os << which << " of sizes " << now[i].sizes() << " for " << was[i].sizes();
            throw CallbackError(IRON_ML_ERR_ARGUMENT, os.str());
        }
        if (now[i].scalar_type() != was[i].scalar_type())
            throw CallbackError(IRON_ML_ERR_ARGUMENT, which + " of " + c10::toString(now[i].scalar_type()) +
                                                          " for " + c10::toString(was[i].scalar_type()));
        if (now[i].device() != was[i].device())
            throw CallbackError(IRON_ML_ERR_ARGUMENT,
                                which + " on " + now[i].device().str() + " for " + was[i].device().str());
        if (now[i].layout() != was[i].layout())
            throw CallbackError(IRON_ML_ERR_ARGUMENT, which + " of another layout");
    }
    return now;
}

struct NodePreHooks : torch::autograd::FunctionPreHook {
    std::shared_ptr<HookList> hooks = std::make_shared<HookList>();
    variable_list operator()(const variable_list &grads) override {
        variable_list v = grads;
        for (const auto &k : hooks->now()) {
            IronMlFunctionCall call;
            call.backward = true;
            call.inputs = v;
            {
                CallScope scope(&call);
                run(k->fn, k->ctx, static_cast<int64_t>(reinterpret_cast<intptr_t>(&call)), "the node's hook");
            }
            if (call.has_results) v = replaced(v, std::move(call.results));
        }
        return v;
    }
};

struct NodePostHooks : torch::autograd::FunctionPostHook {
    std::shared_ptr<HookList> hooks = std::make_shared<HookList>();
    variable_list operator()(const variable_list &outputs, const variable_list &inputs) override {
        variable_list v = outputs;
        for (const auto &k : hooks->now()) {
            IronMlFunctionCall call;
            call.backward = true;
            call.inputs = inputs;
            call.outputs = v;
            {
                CallScope scope(&call);
                run(k->fn, k->ctx, static_cast<int64_t>(reinterpret_cast<intptr_t>(&call)), "the node's hook");
            }
            if (call.has_results) v = replaced(v, std::move(call.results));
        }
        return v;
    }
};

struct PostAccumulateHooks : torch::autograd::PostAccumulateGradHook {
    std::shared_ptr<HookList> hooks = std::make_shared<HookList>();
    void operator()(const at::Tensor &leaf) override {
        // The hook may replace the leaf's hooks: keep what this uses.
        auto run_now = hooks->now();
        at::Tensor t = leaf;
        for (const auto &k : run_now) {
            std::unique_ptr<IronMlTensor, void (*)(IronMlTensor *)> h(new_handle(t), iron_ml_tensor_release);
            run(k->fn, k->ctx, static_cast<int64_t>(reinterpret_cast<intptr_t>(h.get())),
                "the post-accumulate hook");
        }
    }
};

// LibTorch keeps the hooks of a node and of a tensor in plain vectors and
// pointers, so two threads that register the first hook of one at the same
// time corrupt them. Held while the bridge looks for its list there, or adds
// it; the list has its own lock. No code of the program runs under it: what
// a hook captured is let go after it (TensorHook). A backward that runs
// through the node meanwhile reads them without this lock: a hook is
// registered before the backward that is to run it.
std::mutex g_registration;

// What LibTorch's list of a tensor's hooks holds. While a hook is removed,
// t_removed is set and takes what the hook captured, to be let go when
// g_registration is free: it can take a lock of the program's, which
// another thread holds while it registers a hook.
thread_local std::vector<std::shared_ptr<Kept>> *t_removed = nullptr;

struct TensorHook {
    std::shared_ptr<Kept> kept;
    explicit TensorHook(std::shared_ptr<Kept> k) : kept(std::move(k)) {}
    TensorHook(const TensorHook &) = default;
    TensorHook &operator=(const TensorHook &) = delete;
    ~TensorHook() {
        // iron_ml_tensor_remove_hook has reserved the room.
        if (t_removed && t_removed->size() < t_removed->capacity()) t_removed->push_back(std::move(kept));
    }
};

template <typename Mine, typename Base>
Mine *find_hooks(const std::vector<std::unique_ptr<Base>> &all) {
    for (const auto &h : all)
        if (auto *mine = dynamic_cast<Mine *>(h.get())) return mine;
    return nullptr;
}

// A callback handed over by the Iron side, owned from here on: released at
// once when there is no memory to keep it.
std::shared_ptr<Kept> keep(IronMlCallbackFn fn, void *ctx, IronMlReleaseFn release) {
    try {
        return std::make_shared<Kept>(fn, ctx, release);
    } catch (...) {
        if (release) release(ctx);
        return nullptr;
    }
}

PostAccumulateHooks *leaf_hooks(const at::Tensor &t, bool make) {
    auto &slot = torch::autograd::impl::post_acc_grad_hooks(t);
    if (!slot) {
        if (!make) return nullptr;
        torch::autograd::impl::set_post_acc_grad_hooks(t, std::make_unique<PostAccumulateHooks>());
        return static_cast<PostAccumulateHooks *>(torch::autograd::impl::post_acc_grad_hooks(t).get());
    }
    return dynamic_cast<PostAccumulateHooks *>(slot.get());
}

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
        auto hook = [held = TensorHook(kept)](const at::Tensor &grad) -> at::Tensor {
            // The hook may remove itself, which frees this lambda: keep
            // what it uses on the stack.
            std::shared_ptr<Kept> k = held.kept;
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
        std::lock_guard<std::mutex> lock(g_registration);
        return static_cast<int64_t>(t->tensor.register_hook(std::move(hook)));
    });
}

IronMlStatus iron_ml_tensor_remove_hook(IronMlTensor *t, int64_t id, char **message) {
    return checked(message, [&] {
        if (!t || !t->tensor.defined()) throw ArgumentError{"the receiver is undefined"};
        if (id < 0) throw ArgumentError{"no hook " + std::to_string(id)};
        std::vector<std::shared_ptr<Kept>> removed;  // let go after the lock
        removed.reserve(4);
        std::lock_guard<std::mutex> lock(g_registration);
        struct Collect {
            explicit Collect(std::vector<std::shared_ptr<Kept>> *v) { t_removed = v; }
            ~Collect() { t_removed = nullptr; }
        } collect(&removed);
        t->tensor.remove_hook(static_cast<unsigned>(id));
    });
}

// ── Autograd nodes ──────────────────────────────────────────────────────────

IronMlStatus iron_ml_tensor_grad_fn(const IronMlTensor *t, IronMlNode **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlNode> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        if (!t || !t->tensor.defined()) throw ArgumentError{"the receiver is undefined"};
        const auto &fn = t->tensor.grad_fn();
        if (fn) made.reset(new IronMlNode(fn));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_node_release(IronMlNode *n) {
    if (n && n->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete n;
}

char *iron_ml_node_name(const IronMlNode *n) {
    try {
        return n ? copy_message(n->node->name()) : nullptr;
    } catch (...) {
        return nullptr;
    }
}

IronMlStatus iron_ml_node_next_functions(const IronMlNode *n, IronMlNode ***out, int64_t *count,
                                         char **message) {
    if (out) *out = nullptr;
    if (count) *count = 0;
    std::vector<std::unique_ptr<IronMlNode>> made;
    IronMlStatus st = checked(message, [&] {
        if (!n) throw ArgumentError{"the receiver is not a node"};
        if (!out || !count) throw ArgumentError{"no output slot"};
        for (const auto &edge : n->node->next_edges())
            made.emplace_back(edge.is_valid() ? new IronMlNode(edge.function) : nullptr);
    });
    if (st != IRON_ML_OK) return st;
    auto **items = static_cast<IronMlNode **>(std::malloc(sizeof(IronMlNode *) * (made.size() + 1)));
    if (!items) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    for (size_t i = 0; i < made.size(); i++) items[i] = made[i].release();
    *out = items;
    *count = static_cast<int64_t>(made.size());
    return st;
}

void iron_ml_nodes_free(IronMlNode **items) { std::free(items); }

IronMlStatus iron_ml_node_register_hook(IronMlNode *n, int32_t post, IronMlCallbackFn fn, void *ctx,
                                        IronMlReleaseFn release, int64_t *id, char **message) {
    if (id) *id = -1;
    std::shared_ptr<Kept> kept = keep(fn, ctx, release);
    if (!kept) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    return produce_value(id, message, [&]() -> int64_t {
        if (!n) throw ArgumentError{"the receiver is not a node"};
        if (!fn) throw ArgumentError{"no hook given"};
        std::lock_guard<std::mutex> lock(g_registration);
        if (post) {
            auto *mine = find_hooks<NodePostHooks>(n->node->post_hooks());
            if (!mine) {
                auto made = std::make_unique<NodePostHooks>();
                mine = made.get();
                n->node->add_post_hook(std::move(made));
            }
            return mine->hooks->add(std::move(kept));
        }
        auto *mine = find_hooks<NodePreHooks>(n->node->pre_hooks());
        if (!mine) {
            auto made = std::make_unique<NodePreHooks>();
            mine = made.get();
            n->node->add_pre_hook(std::move(made));
        }
        return mine->hooks->add(std::move(kept));
    });
}

IronMlStatus iron_ml_node_remove_hook(IronMlNode *n, int32_t post, int64_t id, char **message) {
    return checked(message, [&] {
        if (!n) throw ArgumentError{"the receiver is not a node"};
        std::shared_ptr<HookList> hooks;
        {
            std::lock_guard<std::mutex> lock(g_registration);
            if (post) {
                if (auto *mine = find_hooks<NodePostHooks>(n->node->post_hooks())) hooks = mine->hooks;
            } else {
                if (auto *mine = find_hooks<NodePreHooks>(n->node->pre_hooks())) hooks = mine->hooks;
            }
        }
        if (!hooks) throw ArgumentError{"no hook " + std::to_string(id)};
        hooks->remove(id);
    });
}

IronMlStatus iron_ml_tensor_register_post_accumulate_grad_hook(IronMlTensor *t, IronMlCallbackFn fn,
                                                               void *ctx, IronMlReleaseFn release,
                                                               int64_t *id, char **message) {
    if (id) *id = -1;
    std::shared_ptr<Kept> kept = keep(fn, ctx, release);
    if (!kept) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    return produce_value(id, message, [&]() -> int64_t {
        if (!t || !t->tensor.defined()) throw ArgumentError{"the receiver is undefined"};
        if (!fn) throw ArgumentError{"no hook given"};
        // The two conditions of torch.Tensor.register_post_accumulate_grad_hook.
        if (!t->tensor.requires_grad())
            throw ArgumentError{"cannot register a hook on a tensor that doesn't require gradient"};
        if (t->tensor.grad_fn())
            throw ArgumentError{"post accumulate grad hooks cannot be registered on non-leaf tensors"};
        std::lock_guard<std::mutex> lock(g_registration);
        auto *mine = leaf_hooks(t->tensor, true);
        if (!mine) throw ArgumentError{"the tensor has a post-accumulate hook of another library"};
        return mine->hooks->add(std::move(kept));
    });
}

IronMlStatus iron_ml_tensor_remove_post_accumulate_grad_hook(IronMlTensor *t, int64_t id, char **message) {
    return checked(message, [&] {
        if (!t || !t->tensor.defined()) throw ArgumentError{"the receiver is undefined"};
        std::shared_ptr<HookList> hooks;
        {
            std::lock_guard<std::mutex> lock(g_registration);
            // A tensor that had a hook has autograd's record, whether it
            // requires a gradient now or not (a parameter frozen since).
            if (torch::autograd::impl::get_autograd_meta(t->tensor))
                if (auto *mine = leaf_hooks(t->tensor, false)) hooks = mine->hooks;
        }
        if (!hooks) throw ArgumentError{"no hook " + std::to_string(id)};
        hooks->remove(id);
    });
}

IronMlStatus iron_ml_queue_callback(IronMlCallbackFn fn, void *ctx, IronMlReleaseFn release,
                                    char **message) {
    std::shared_ptr<Kept> kept = keep(fn, ctx, release);
    if (!kept) return fail(message, IRON_ML_ERR_OUT_OF_MEMORY, "out of memory");
    return checked(message, [&] {
        if (!fn) throw ArgumentError{"no callback given"};
        torch::autograd::Engine::get_default_engine().queue_callback(
            [kept] { run(kept->fn, kept->ctx, 0, "the queued callback"); });
    });
}

IronMlStatus iron_ml_call_outputs(IronMlFunctionCall *c, IronMlTensor ***out, int64_t *count,
                                  char **message) {
    return list_out(out, count, message, [&] { return live(c)->outputs; });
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
        IronMlFunctionCall *call = with_context(c);
        if (call->backward) throw ArgumentError{"save_for_backward is for forward"};
        call->ctx->save_for_backward(defined_list(items, n));
    });
}

IronMlStatus iron_ml_call_saved(IronMlFunctionCall *c, IronMlTensor ***out, int64_t *count,
                                char **message) {
    return list_out(out, count, message, [&] {
        IronMlFunctionCall *call = with_context(c);
        if (!call->backward) throw ArgumentError{"saved tensors are read in backward"};
        return call->ctx->get_saved_variables();
    });
}

IronMlStatus iron_ml_call_mark_dirty(IronMlFunctionCall *c, IronMlTensor *const *items, int64_t n,
                                     char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = with_context(c);
        if (call->backward) throw ArgumentError{"mark_dirty is for forward"};
        call->ctx->mark_dirty(defined_list(items, n));
    });
}

IronMlStatus iron_ml_call_mark_non_differentiable(IronMlFunctionCall *c, IronMlTensor *const *items,
                                                  int64_t n, char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = with_context(c);
        if (call->backward) throw ArgumentError{"mark_non_differentiable is for forward"};
        call->ctx->mark_non_differentiable(defined_list(items, n));
    });
}

IronMlStatus iron_ml_call_set_materialize_grads(IronMlFunctionCall *c, int32_t on, char **message) {
    return checked(message, [&] {
        IronMlFunctionCall *call = with_context(c);
        if (call->backward) throw ArgumentError{"set_materialize_grads is for forward"};
        call->ctx->set_materialize_grads(on != 0);
    });
}

IronMlStatus iron_ml_call_needs_input_grad(IronMlFunctionCall *c, int64_t i, int32_t *out,
                                           char **message) {
    return produce_value(out, message, [&]() -> int32_t {
        IronMlFunctionCall *call = with_context(c);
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
        IronMlFunctionCall *call = with_context(c);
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
        IronMlFunctionCall *call = with_context(c);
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
