// iron_ml_optim.cpp -- torch::optim behind the ml module's optimizers and
// schedulers (stdlib/ml_optim.iron): upstream's own optimizer classes, so
// a step, its state and its archive are upstream's. A loss closure (LBFGS,
// or any optimizer's step_with) is an Iron function the bridge calls
// through a C function pointer on the calling thread, during the step.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <torch/optim/schedulers/reduce_on_plateau_scheduler.h>
#include <torch/optim/schedulers/step_lr.h>

#include <deque>

using namespace iron_ml;

struct IronMlOptimizer {
    std::atomic<int64_t> refs{1};
    int32_t kind = 0;
    std::shared_ptr<torch::optim::Optimizer> optimizer;
};

struct IronMlScheduler {
    std::atomic<int64_t> refs{1};
    // The scheduler refers to the optimizer: the handle keeps it alive.
    std::shared_ptr<torch::optim::Optimizer> optimizer;
    std::unique_ptr<torch::optim::LRScheduler> step_lr;
    std::unique_ptr<torch::optim::ReduceLROnPlateauScheduler> plateau;
};

namespace {

struct Numbers {
    const double *f;
    int64_t nf;
    const int64_t *i;
    int64_t ni;
    int64_t fi = 0, ii = 0;

    double num() {
        if (fi >= nf) throw ArgumentError{"the optimizer options are short of numbers"};
        return f[fi++];
    }
    int64_t integer() {
        if (ii >= ni) throw ArgumentError{"the optimizer options are short of integers"};
        return i[ii++];
    }
    bool flag() { return integer() != 0; }
    void done() const {
        if (fi != nf || ii != ni) throw ArgumentError{"the optimizer options are too long"};
    }
};

// The options of kind, in the order stdlib/ml_optim.iron packs them.
std::unique_ptr<torch::optim::OptimizerOptions> options_of(int32_t kind, Numbers &n) {
    namespace o = torch::optim;
    std::unique_ptr<o::OptimizerOptions> out;
    switch (kind) {
        case IRON_ML_OPTIM_SGD: {
            auto x = std::make_unique<o::SGDOptions>(n.num());
            x->momentum(n.num());
            x->dampening(n.num());
            x->weight_decay(n.num());
            x->nesterov(n.flag());
            out = std::move(x);
            break;
        }
        case IRON_ML_OPTIM_ADAM:
        case IRON_ML_OPTIM_ADAMW: {
            double lr = n.num(), b1 = n.num(), b2 = n.num(), eps = n.num(), wd = n.num();
            bool ams = n.flag();
            if (kind == IRON_ML_OPTIM_ADAM) {
                auto x = std::make_unique<o::AdamOptions>(lr);
                x->betas(std::make_tuple(b1, b2)).eps(eps).weight_decay(wd).amsgrad(ams);
                out = std::move(x);
            } else {
                auto x = std::make_unique<o::AdamWOptions>(lr);
                x->betas(std::make_tuple(b1, b2)).eps(eps).weight_decay(wd).amsgrad(ams);
                out = std::move(x);
            }
            break;
        }
        case IRON_ML_OPTIM_ADAGRAD: {
            auto x = std::make_unique<o::AdagradOptions>(n.num());
            x->lr_decay(n.num());
            x->weight_decay(n.num());
            x->initial_accumulator_value(n.num());
            x->eps(n.num());
            out = std::move(x);
            break;
        }
        case IRON_ML_OPTIM_RMSPROP: {
            auto x = std::make_unique<o::RMSpropOptions>(n.num());
            x->alpha(n.num());
            x->eps(n.num());
            x->weight_decay(n.num());
            x->momentum(n.num());
            x->centered(n.flag());
            out = std::move(x);
            break;
        }
        case IRON_ML_OPTIM_LBFGS: {
            auto x = std::make_unique<o::LBFGSOptions>(n.num());
            x->tolerance_grad(n.num());
            x->tolerance_change(n.num());
            x->max_iter(n.integer());
            bool has_max_eval = n.flag();
            int64_t max_eval = n.integer();
            if (has_max_eval) x->max_eval(max_eval);
            x->history_size(n.integer());
            if (n.flag()) x->line_search_fn("strong_wolfe");
            out = std::move(x);
            break;
        }
        default: throw ArgumentError{"unknown optimizer kind " + std::to_string(kind)};
    }
    n.done();
    return out;
}

std::shared_ptr<torch::optim::Optimizer> make_optimizer(int32_t kind, std::vector<at::Tensor> params,
                                                        Numbers &n) {
    namespace o = torch::optim;
    auto opts = options_of(kind, n);
    switch (kind) {
        case IRON_ML_OPTIM_SGD:
            return std::make_shared<o::SGD>(params, static_cast<o::SGDOptions &>(*opts));
        case IRON_ML_OPTIM_ADAM:
            return std::make_shared<o::Adam>(params, static_cast<o::AdamOptions &>(*opts));
        case IRON_ML_OPTIM_ADAMW:
            return std::make_shared<o::AdamW>(params, static_cast<o::AdamWOptions &>(*opts));
        case IRON_ML_OPTIM_ADAGRAD:
            return std::make_shared<o::Adagrad>(params, static_cast<o::AdagradOptions &>(*opts));
        case IRON_ML_OPTIM_RMSPROP:
            return std::make_shared<o::RMSprop>(params, static_cast<o::RMSpropOptions &>(*opts));
        case IRON_ML_OPTIM_LBFGS:
            return std::make_shared<o::LBFGS>(params, static_cast<o::LBFGSOptions &>(*opts));
        default: throw ArgumentError{"unknown optimizer kind " + std::to_string(kind)};
    }
}

IronMlOptimizer *require(IronMlOptimizer *o) {
    if (!o || !o->optimizer) throw ArgumentError{"the optimizer is not an optimizer"};
    return o;
}

torch::optim::OptimizerParamGroup &group_of(IronMlOptimizer *o, int64_t g) {
    auto &groups = require(o)->optimizer->param_groups();
    if (g < 0 || g >= static_cast<int64_t>(groups.size()))
        throw ArgumentError{"parameter group " + std::to_string(g) + " is out of range for " +
                            std::to_string(groups.size()) + " groups"};
    return groups[static_cast<size_t>(g)];
}

// The loss closure's failure, carried out of the step without unwinding
// through LibTorch as anything but an exception it lets pass.
struct ClosureFailed {};

const char *const kKindKey = "iron_ml_optimizer";

const char *kind_name(int32_t kind) {
    switch (kind) {
        case IRON_ML_OPTIM_SGD: return "SGD";
        case IRON_ML_OPTIM_ADAM: return "Adam";
        case IRON_ML_OPTIM_ADAMW: return "AdamW";
        case IRON_ML_OPTIM_ADAGRAD: return "Adagrad";
        case IRON_ML_OPTIM_RMSPROP: return "RMSprop";
        case IRON_ML_OPTIM_LBFGS: return "LBFGS";
        default: return "unknown";
    }
}

// "an Adam", "an SGD", "an LBFGS", "an RMSprop": every name takes "an".
std::string article(const std::string &name) { return "an " + name; }

// An optimizer of the same class over the same groups of parameters, with
// copies of their options and no state.
template <typename O, typename Options>
std::shared_ptr<torch::optim::Optimizer> same_as(const torch::optim::Optimizer &from) {
    std::vector<torch::optim::OptimizerParamGroup> groups;
    for (const auto &g : from.param_groups()) {
        if (g.has_options())
            groups.emplace_back(g.params(), g.options().clone());
        else
            groups.emplace_back(g.params());
    }
    return std::make_shared<O>(groups, static_cast<const Options &>(from.defaults()));
}

std::shared_ptr<torch::optim::Optimizer> same_optimizer(int32_t kind, torch::optim::Optimizer &from) {
    namespace o = torch::optim;
    switch (kind) {
        case IRON_ML_OPTIM_SGD: return same_as<o::SGD, o::SGDOptions>(from);
        case IRON_ML_OPTIM_ADAM: return same_as<o::Adam, o::AdamOptions>(from);
        case IRON_ML_OPTIM_ADAMW: return same_as<o::AdamW, o::AdamWOptions>(from);
        case IRON_ML_OPTIM_ADAGRAD: return same_as<o::Adagrad, o::AdagradOptions>(from);
        case IRON_ML_OPTIM_RMSPROP: return same_as<o::RMSprop, o::RMSpropOptions>(from);
        case IRON_ML_OPTIM_LBFGS: return same_as<o::LBFGS, o::LBFGSOptions>(from);
        default: throw ArgumentError{"unknown optimizer kind " + std::to_string(kind)};
    }
}

// Calls visit(name, tensor) for every tensor the state of one parameter
// holds that has the parameter's size (an undefined one when the step
// needs it and the state lacks it), and lets visit replace it.
template <typename V>
void visit_state(int32_t kind, torch::optim::OptimizerParamState &state, V &&visit) {
    namespace o = torch::optim;
// A tensor the optimizer's step reads whatever its options are, and one
// it reads under some options only (LibTorch does not write an undefined
// tensor, and reads a file without it).
#define IRON_ML_STATE_TENSOR(State, field) IRON_ML_STATE_FIELD(State, field, true)
#define IRON_ML_STATE_OPTIONAL(State, field) IRON_ML_STATE_FIELD(State, field, false)
#define IRON_ML_STATE_FIELD(State, field, required)                        \
    {                                                                      \
        auto &st = static_cast<State &>(state);                            \
        at::Tensor t = st.field();                                         \
        if ((t.defined() || required) && visit(#field, t)) st.field(t);    \
    }
    switch (kind) {
        case IRON_ML_OPTIM_SGD:
            IRON_ML_STATE_OPTIONAL(o::SGDParamState, momentum_buffer)
            break;
        case IRON_ML_OPTIM_ADAM:
            IRON_ML_STATE_TENSOR(o::AdamParamState, exp_avg)
            IRON_ML_STATE_TENSOR(o::AdamParamState, exp_avg_sq)
            IRON_ML_STATE_OPTIONAL(o::AdamParamState, max_exp_avg_sq)
            break;
        case IRON_ML_OPTIM_ADAMW:
            IRON_ML_STATE_TENSOR(o::AdamWParamState, exp_avg)
            IRON_ML_STATE_TENSOR(o::AdamWParamState, exp_avg_sq)
            IRON_ML_STATE_OPTIONAL(o::AdamWParamState, max_exp_avg_sq)
            break;
        case IRON_ML_OPTIM_ADAGRAD:
            IRON_ML_STATE_TENSOR(o::AdagradParamState, sum)
            break;
        case IRON_ML_OPTIM_RMSPROP:
            IRON_ML_STATE_TENSOR(o::RMSpropParamState, square_avg)
            IRON_ML_STATE_OPTIONAL(o::RMSpropParamState, momentum_buffer)
            IRON_ML_STATE_OPTIONAL(o::RMSpropParamState, grad_avg)
            break;
        default: break;
    }
#undef IRON_ML_STATE_TENSOR
#undef IRON_ML_STATE_OPTIONAL
#undef IRON_ML_STATE_FIELD
}

// LBFGS keeps one state, under its first parameter, of vectors as long as
// all the parameters together.
template <typename V>
void visit_lbfgs(torch::optim::LBFGSParamState &st, V &&visit) {
    auto one = [&](const char *name, at::Tensor t) {
        if (t.defined()) visit(name, t);
        return t;
    };
    st.d(one("d", st.d()));
    st.prev_flat_grad(one("prev_flat_grad", st.prev_flat_grad()));
    std::deque<at::Tensor> dirs = st.old_dirs(), stps = st.old_stps();
    for (auto &t : dirs) t = one("old_dirs", t);
    for (auto &t : stps) t = one("old_stps", t);
    st.old_dirs(dirs);
    st.old_stps(stps);
}

// What in the state of optimizer does not fit its parameters, or "".
std::string state_difference(int32_t kind, torch::optim::Optimizer &optimizer) {
    std::string out;
    auto &states = optimizer.state();
    const auto &groups = optimizer.param_groups();
    if (kind == IRON_ML_OPTIM_LBFGS) {
        if (groups.empty() || groups[0].params().empty()) return out;
        const at::Tensor &first = groups[0].params()[0];
        auto it = states.find(first.unsafeGetTensorImpl());
        if (it == states.end() || !it->second) return out;
        int64_t total = 0;
        for (const auto &g : groups)
            for (const auto &p : g.params()) total += p.numel();
        visit_lbfgs(static_cast<torch::optim::LBFGSParamState &>(*it->second),
                    [&](const char *name, at::Tensor &t) {
                        if (out.empty() && (t.dim() != 1 || t.numel() != total ||
                                            t.scalar_type() != first.scalar_type()))
                            out = std::string(name) + " is " + describe_tensor(t) +
                                  " in the archive, and the parameters have " + std::to_string(total) +
                                  " elements of " + c10::toString(first.scalar_type());
                        return false;
                    });
        return out;
    }
    for (size_t g = 0; g < groups.size(); g++) {
        const auto &params = groups[g].params();
        for (size_t i = 0; i < params.size(); i++) {
            const at::Tensor &p = params[i];
            auto it = states.find(p.unsafeGetTensorImpl());
            if (it == states.end()) continue;
            // LibTorch gives the state of the archive to the first of two
            // parameters that name it and leaves the second an empty one,
            // which the next step would read: two parameters of the
            // archive with one key, or one tensor twice in the optimizer.
            if (!it->second)
                return "parameter " + std::to_string(i) + " of group " + std::to_string(g) +
                       " is in the optimizer or in the archive more than once, and its state cannot be loaded";
            visit_state(kind, *it->second, [&](const char *name, at::Tensor &t) {
                const std::string where = std::string(name) + " of parameter " + std::to_string(i) +
                                          " of group " + std::to_string(g);
                if (!out.empty()) return false;
                if (!t.defined())
                    out = where + " is missing from the archive";
                else if (t.sizes() != p.sizes() || t.scalar_type() != p.scalar_type() ||
                         t.layout() != p.layout())
                    out = where + " is " + describe_tensor(t) + " in the archive, and the parameter is " +
                          describe_tensor(p);
                return false;
            });
            if (!out.empty()) return out;
        }
    }
    return out;
}

// Replaces every tensor of the state by a copy on its parameter's device.
void own_state(int32_t kind, torch::optim::Optimizer &optimizer) {
    // A copy made in an inference mode region could not be stepped after
    // the region. Leaving inference mode turns gradients on, so the
    // no-grad guard comes second.
    c10::InferenceMode not_inference(false);
    torch::NoGradGuard no_grad;
    auto &states = optimizer.state();
    const auto &groups = optimizer.param_groups();
    if (kind == IRON_ML_OPTIM_LBFGS) {
        if (groups.empty() || groups[0].params().empty()) return;
        const at::Tensor &first = groups[0].params()[0];
        auto it = states.find(first.unsafeGetTensorImpl());
        if (it == states.end() || !it->second) return;
        auto &st = static_cast<torch::optim::LBFGSParamState &>(*it->second);
        visit_lbfgs(st, [&](const char *, at::Tensor &t) {
            t = t.to(first.device(), t.scalar_type(), false, true);
            return true;
        });
        auto own = [&](at::Tensor t) {
            return t.defined() ? t.to(first.device(), t.scalar_type(), false, true) : t;
        };
        st.H_diag(own(st.H_diag()));
        std::deque<at::Tensor> ro = st.ro();
        for (auto &t : ro) t = own(t);
        st.ro(ro);
        if (st.al().has_value()) {
            std::vector<at::Tensor> al = *st.al();
            for (auto &t : al) t = own(t);
            st.al(al);
        }
        return;
    }
    for (const auto &g : groups) {
        for (const auto &p : g.params()) {
            auto it = states.find(p.unsafeGetTensorImpl());
            if (it == states.end() || !it->second) continue;
            visit_state(kind, *it->second, [&](const char *, at::Tensor &t) {
                if (!t.defined()) return false;
                t = t.to(p.device(), t.scalar_type(), false, true);
                return true;
            });
        }
    }
}

}  // namespace

extern "C" {

IronMlStatus iron_ml_optimizer_new(int32_t kind, IronMlTensor *const *params, int64_t n,
                                   const double *nums, int64_t n_nums, const int64_t *ints,
                                   int64_t n_ints, IronMlOptimizer **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlOptimizer> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        check_buffer(nums, n_nums);
        check_buffer(ints, n_ints);
        Numbers num{nums, n_nums, ints, n_ints};
        made.reset(new IronMlOptimizer());
        made->kind = kind;
        made->optimizer = make_optimizer(kind, tensor_list(params, n), num);
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_optimizer_release(IronMlOptimizer *o) {
    if (o && o->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete o;
}

IronMlStatus iron_ml_optimizer_add_param_group(IronMlOptimizer *o, IronMlTensor *const *params,
                                               int64_t n, int32_t has_options, const double *nums,
                                               int64_t n_nums, const int64_t *ints, int64_t n_ints,
                                               char **message) {
    return checked(message, [&] {
        require(o);
        std::vector<at::Tensor> ps = tensor_list(params, n);
        // A parameter already in a group would be stepped once for each
        // group it is in. LibTorch's C++ optimizers do not look; PyTorch's
        // add_param_group refuses it, and so does the bridge.
        for (const auto &group : o->optimizer->param_groups()) {
            for (const auto &have : group.params()) {
                for (size_t i = 0; i < ps.size(); i++) {
                    if (ps[i].unsafeGetTensorImpl() == have.unsafeGetTensorImpl())
                        throw ArgumentError{"parameter " + std::to_string(i) +
                                            " of the new group is already in a group of this optimizer"};
                }
            }
        }
        if (has_options) {
            check_buffer(nums, n_nums);
            check_buffer(ints, n_ints);
            Numbers num{nums, n_nums, ints, n_ints};
            o->optimizer->add_param_group(torch::optim::OptimizerParamGroup(ps, options_of(o->kind, num)));
        } else {
            o->optimizer->add_param_group(torch::optim::OptimizerParamGroup(ps));
        }
    });
}

int64_t iron_ml_optimizer_group_count(IronMlOptimizer *o) {
    return o && o->optimizer ? static_cast<int64_t>(o->optimizer->param_groups().size()) : 0;
}

IronMlStatus iron_ml_optimizer_group_lr(IronMlOptimizer *o, int64_t g, double *out, char **message) {
    return produce_value(out, message, [&] { return group_of(o, g).options().get_lr(); });
}

IronMlStatus iron_ml_optimizer_set_group_lr(IronMlOptimizer *o, int64_t g, double lr, char **message) {
    return checked(message, [&] { group_of(o, g).options().set_lr(lr); });
}

IronMlStatus iron_ml_optimizer_group_params(IronMlOptimizer *o, int64_t g, IronMlTensor ***out,
                                            int64_t *count, char **message) {
    return produce_list(out, count, message, [&] { return group_of(o, g).params(); });
}

IronMlStatus iron_ml_optimizer_zero_grad(IronMlOptimizer *o, int32_t set_to_none, char **message) {
    return checked(message, [&] { require(o)->optimizer->zero_grad(set_to_none != 0); });
}

IronMlStatus iron_ml_optimizer_step(IronMlOptimizer *o, char **message) {
    return checked(message, [&] {
        require(o);
        if (o->kind == IRON_ML_OPTIM_LBFGS)
            throw ArgumentError{"LBFGS needs a loss closure: use step_with"};
        o->optimizer->step();
    });
}

IronMlStatus iron_ml_optimizer_step_closure(IronMlOptimizer *o, IronMlLossClosure fn, void *ctx,
                                            double *loss, char **message) {
    bool closure_failed = false;
    IronMlStatus st = produce_value(loss, message, [&]() -> double {
        require(o);
        if (!fn) throw ArgumentError{"no loss closure"};
        at::Tensor r = o->optimizer->step([&]() -> at::Tensor {
            IronMlTensor *h = fn(ctx);
            if (!h) {
                closure_failed = true;
                throw ClosureFailed{};
            }
            at::Tensor t = h->tensor;
            iron_ml_tensor_release(h);
            return t;
        });
        return r.defined() ? r.item<double>() : std::nan("");
    });
    // The closure's own error is the caller's to report; the bridge's
    // message for the exception it threw is not.
    if (closure_failed) {
        if (message && *message) {
            std::free(*message);
            *message = nullptr;
        }
        return IRON_ML_ERR_BACKEND;
    }
    return st;
}

IronMlStatus iron_ml_optimizer_save(IronMlOptimizer *o, IronMlOutputArchive *a, char **message) {
    return checked(message, [&] {
        require(o);
        if (!a) throw ArgumentError{"the archive is not an archive"};
        o->optimizer->save(a->archive);
        // LibTorch's archive does not say which optimizer wrote it, and
        // Adam's and AdamW's have the same keys. LibTorch's own load reads
        // the keys it knows and passes over this one.
        a->archive.write(kKindKey, c10::IValue(std::string(kind_name(o->kind))));
    });
}

IronMlStatus iron_ml_optimizer_load(IronMlOptimizer *o, IronMlInputArchive *a, char **message) {
    return checked(message, [&] {
        require(o);
        if (!a) throw ArgumentError{"the archive is not an archive"};
        c10::IValue saved_kind;
        if (a->archive.try_read(kKindKey, saved_kind) && saved_kind.isString() &&
            saved_kind.toStringRef() != kind_name(o->kind))
            throw ArgumentError{"the archive holds the state of " + article(saved_kind.toStringRef()) +
                                " optimizer, and this optimizer is " + article(kind_name(o->kind))};
        // The format LibTorch wrote before 1.5 (lists of buffers by
        // position) is not read: LibTorch's reader of it reads past the
        // parameters when the file has more buffers than the optimizer
        // has parameters.
        c10::IValue version;
        if (!a->archive.try_read("pytorch_version", version))
            throw ArgumentError{"the archive does not hold the state of an optimizer: it has no key "
                                "'pytorch_version' (the format of LibTorch before 1.5 is not read)"};
        // LibTorch's load compares the number of groups and of parameters
        // and nothing else: a state of other sizes loads, and the next
        // step fails or, where the sizes broadcast, goes on with it. Load
        // into an optimizer of the same kind over the same parameters
        // first and compare what arrived there, so that a load that is
        // refused has changed nothing.
        std::shared_ptr<torch::optim::Optimizer> trial = same_optimizer(o->kind, *o->optimizer);
        std::string refused;
        try {
            trial->load(a->archive);
        } catch (const c10::Error &e) {
            refused = e.what_without_backtrace();
        } catch (const std::exception &e) {
            // A key of the state that is not a number.
            refused = e.what();
        }
        if (!refused.empty())
            throw ArgumentError{"the archive does not hold the state of " + article(kind_name(o->kind)) +
                                " optimizer over these parameters: " + refused};
        std::string difference = state_difference(o->kind, *trial);
        if (!difference.empty())
            throw ArgumentError{"the archive does not match the optimizer: " + difference};
        // The optimizer becomes the saved one: LibTorch's load leaves the
        // state of a parameter the archive has no state for as it was.
        // Adagrad keeps a state for every parameter from the start, and
        // so does its archive.
        if (o->kind != IRON_ML_OPTIM_ADAGRAD) {
            for (const auto &g : o->optimizer->param_groups())
                for (const auto &p : g.params()) o->optimizer->state().erase(p.unsafeGetTensorImpl());
        }
        o->optimizer->load(a->archive);
        // The state is the archive's own tensors: give the optimizer its
        // own, beside its parameters, so that a second optimizer loaded
        // from the archive does not step this one's state.
        own_state(o->kind, *o->optimizer);
    });
}

// ── Schedulers ──────────────────────────────────────────────────────────────

IronMlStatus iron_ml_step_lr_new(IronMlOptimizer *o, int64_t step_size, double gamma,
                                 IronMlScheduler **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlScheduler> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        require(o);
        if (step_size <= 0) throw ArgumentError{"step_size must be positive"};
        made.reset(new IronMlScheduler());
        made->optimizer = o->optimizer;
        made->step_lr = std::make_unique<torch::optim::StepLR>(*o->optimizer, static_cast<unsigned>(step_size), gamma);
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_plateau_new(IronMlOptimizer *o, int32_t max_mode, double factor, int64_t patience,
                                 double threshold, int32_t abs_threshold, int64_t cooldown,
                                 const double *min_lr, int64_t n_min_lr, double eps,
                                 IronMlScheduler **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlScheduler> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        require(o);
        check_buffer(min_lr, n_min_lr);
        using P = torch::optim::ReduceLROnPlateauScheduler;
        std::vector<float> mins;
        for (int64_t i = 0; i < n_min_lr; i++) mins.push_back(static_cast<float>(min_lr[i]));
        made.reset(new IronMlScheduler());
        made->optimizer = o->optimizer;
        made->plateau = std::make_unique<P>(
            *o->optimizer, max_mode ? P::SchedulerMode::max : P::SchedulerMode::min,
            static_cast<float>(factor), static_cast<int>(patience), threshold,
            abs_threshold ? P::ThresholdMode::abs : P::ThresholdMode::rel, static_cast<int>(cooldown),
            mins, eps, false);
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_scheduler_release(IronMlScheduler *s) {
    if (s && s->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete s;
}

IronMlStatus iron_ml_scheduler_step(IronMlScheduler *s, int32_t has_metric, double metric,
                                    char **message) {
    return checked(message, [&] {
        if (!s) throw ArgumentError{"the scheduler is not a scheduler"};
        if (s->plateau) {
            if (!has_metric) throw ArgumentError{"ReduceLROnPlateau steps on a metric"};
            s->plateau->step(static_cast<float>(metric));
        } else {
            s->step_lr->step();
        }
    });
}

}  // extern "C"
