// iron_ml_optim.cpp -- torch::optim behind the ml module's optimizers and
// schedulers (stdlib/ml_optim.iron): upstream's own optimizer classes, so
// a step, its state and its archive are upstream's. A loss closure (LBFGS,
// or any optimizer's step_with) is an Iron function the bridge calls
// through a C function pointer on the calling thread, during the step.
// The gradient scaler is upstream's torch.amp.GradScaler, which exists in
// Python only, followed line by line (see IronMlGradScaler).

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <torch/optim/schedulers/reduce_on_plateau_scheduler.h>
#include <torch/optim/schedulers/step_lr.h>

#include <deque>
#include <map>
#include <mutex>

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

// A tensor that is twice in a list of parameters would be stepped twice,
// and its state updated twice, at every step (#2839): LibTorch's C++
// optimizers take the list as it is. MlModule.parameters() lists a tensor
// registered under two names once, as PyTorch does; a list that still
// holds one tensor twice is refused where it is given. what names the
// list in the message ("the list", "the new group").
void refuse_repeated(const std::vector<at::Tensor> &ps, const char *what) {
    std::map<const c10::TensorImpl *, size_t> first;
    for (size_t i = 0; i < ps.size(); i++) {
        auto seen = first.emplace(ps[i].unsafeGetTensorImpl(), i);
        if (!seen.second)
            throw ArgumentError{"parameter " + std::to_string(i) + " of " + what + " is parameter " +
                                std::to_string(seen.first->second) +
                                " again: an optimizer holds a tensor once"};
    }
}

IronMlOptimizer *require(IronMlOptimizer *o) {
    if (!o || !o->optimizer) throw ArgumentError{"the optimizer is not an optimizer"};
    return o;
}

// LibTorch's Adagrad makes the state of a parameter (the sum, filled with
// initial_accumulator_value) in its constructor only, and its step needs
// one for every parameter: a group added later had none, and could not be
// stepped (#2838). An Adagrad over the new parameters alone makes them,
// and refuses the options its constructor refuses.
std::shared_ptr<torch::optim::Optimizer> new_adagrad(const std::vector<at::Tensor> &ps,
                                                     const torch::optim::OptimizerOptions &opts) {
    // A state made in an inference mode region could not be stepped after
    // the region.
    c10::InferenceMode not_inference(false);
    torch::NoGradGuard no_grad;
    return std::make_shared<torch::optim::Adagrad>(ps, static_cast<const torch::optim::AdagradOptions &>(opts));
}

// LibTorch looks some states up in a way that leaves an empty one behind
// when there is none, and its save reads through an empty one.
void refuse_empty_state(torch::optim::Optimizer &optimizer) {
    for (const auto &st : optimizer.state())
        if (!st.second)
            throw ArgumentError{"the optimizer holds an empty state for one of its parameters and cannot be saved"};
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
            // archive with one key. (An optimizer holds a tensor once
            // since #2839, so its own parameters cannot be the cause.)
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
        std::vector<at::Tensor> ps = tensor_list(params, n);
        refuse_repeated(ps, "the list");
        made.reset(new IronMlOptimizer());
        made->kind = kind;
        made->optimizer = make_optimizer(kind, std::move(ps), num);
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
        // LibTorch checks this in the constructor and asserts it in every
        // step, but its add_param_group does not look, and a group cannot
        // be taken out again.
        if (o->kind == IRON_ML_OPTIM_LBFGS)
            throw ArgumentError{"LBFGS takes one parameter group, the one it was made with"};
        std::vector<at::Tensor> ps = tensor_list(params, n);
        // A parameter already in a group would be stepped once for each
        // group it is in. LibTorch's C++ optimizers do not look; PyTorch's
        // add_param_group refuses it, and so does the bridge. A tensor
        // twice in the new group is refused as it is in the constructor.
        refuse_repeated(ps, "the new group");
        for (const auto &group : o->optimizer->param_groups()) {
            for (const auto &have : group.params()) {
                for (size_t i = 0; i < ps.size(); i++) {
                    if (ps[i].unsafeGetTensorImpl() == have.unsafeGetTensorImpl())
                        throw ArgumentError{"parameter " + std::to_string(i) +
                                            " of the new group is already in a group of this optimizer"};
                }
            }
        }
        std::unique_ptr<torch::optim::OptimizerOptions> opts;
        if (has_options) {
            check_buffer(nums, n_nums);
            check_buffer(ints, n_ints);
            Numbers num{nums, n_nums, ints, n_ints};
            opts = options_of(o->kind, num);
        }
        // Made before the group is added, so that a failure adds nothing.
        std::shared_ptr<torch::optim::Optimizer> fresh;
        if (o->kind == IRON_ML_OPTIM_ADAGRAD)
            fresh = new_adagrad(ps, opts ? *opts : o->optimizer->defaults());
        o->optimizer->add_param_group(opts ? torch::optim::OptimizerParamGroup(ps, std::move(opts))
                                           : torch::optim::OptimizerParamGroup(ps));
        if (fresh)
            for (auto &st : fresh->state()) o->optimizer->state()[st.first] = std::move(st.second);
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
            // Before the step, so that nothing is stepped.
            if (!t.defined()) throw ArgumentError{"the closure returned an undefined tensor as the loss"};
            return t;
        });
        if (!r.defined()) throw ArgumentError{"the step returned no loss"};
        return r.item<double>();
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
        refuse_empty_state(*o->optimizer);
        if (o->kind == IRON_ML_OPTIM_LBFGS) {
            // LBFGS allocates history_size slots for the coefficients of
            // its two-loop recursion. Only the first old_dirs.size() are
            // defined, and the archive writer cannot store the rest.
            // The next recursion writes every coefficient it reads. Omit
            // this scratch vector on a copy, leaving the live step alone.
            auto copy = same_optimizer(o->kind, *o->optimizer);
            using State = torch::optim::LBFGSParamState;
            for (const auto &[key, value] : o->optimizer->state()) {
                auto state = std::make_unique<State>(static_cast<const State &>(*value));
                state->al(std::nullopt);
                copy->state()[key] = std::move(state);
            }
            copy->save(a->archive);
        } else {
            o->optimizer->save(a->archive);
        }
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

// ── Gradient scaler ─────────────────────────────────────────────────────────
//
// Upstream torch.amp.GradScaler (torch/amp/grad_scaler.py of PyTorch
// 2.15.0) in C++: the same states, checks, messages and order of tensor
// operations, and the same ATen kernels for the work on the device
// (_amp_foreach_non_finite_check_and_unscale_, _amp_update_scale_), so a
// training loop takes the steps PyTorch takes and ends with the same
// scale. The fused-optimizer branch of upstream's step has no C++
// optimizer to serve and is left out. Calls are serialized by the lock.
struct IronMlGradScaler {
    std::atomic<int64_t> refs{1};
    std::mutex lock;
    c10::DeviceType device = c10::DeviceType::CUDA;
    bool enabled = true;
    double init_scale = 65536.0;
    double growth_factor = 2.0;
    double backoff_factor = 0.5;
    int64_t growth_interval = 2000;
    int64_t init_growth_tracker = 0;
    // Made by the first scale(), on the device of its tensor.
    at::Tensor scale;
    at::Tensor growth_tracker;
    // Upstream's _per_optimizer_states (a dict by id(optimizer), in the
    // order of first use); the optimizer is kept so that its address is
    // not reused while it is a key.
    struct OptimizerState {
        std::shared_ptr<torch::optim::Optimizer> optimizer;
        int stage = 0;
        std::vector<std::pair<c10::Device, at::Tensor>> found_inf_per_device;
    };
    std::vector<OptimizerState> per_optimizer;
};

namespace {

// Upstream's OptState.
enum { kReady = 0, kUnscaled = 1, kStepped = 2 };

IronMlGradScaler *require_scaler(IronMlGradScaler *s) {
    if (!s) throw ArgumentError{"the gradient scaler is not a gradient scaler"};
    return s;
}

// The tensor of an upstream _MultiDeviceReplicator for device: a copy of
// master made on the first request.
at::Tensor replica(std::vector<std::pair<c10::Device, at::Tensor>> &copies, const at::Tensor &master,
                   c10::Device device) {
    for (auto &c : copies)
        if (c.first == device) return c.second;
    at::Tensor t = master.to(device, master.scalar_type(), /*non_blocking=*/true, /*copy=*/true);
    copies.emplace_back(device, t);
    return t;
}

void check_scale_growth_tracker(IronMlGradScaler *s, const char *funcname) {
    const std::string fix =
        "This may indicate your program did not use scaler.scale(loss) earlier in the iteration.";
    if (!s->scale.defined())
        throw ArgumentError{std::string("Attempted ") + funcname + " but the scale is not made yet.  " + fix};
    if (!s->growth_tracker.defined())
        throw ArgumentError{std::string("Attempted ") + funcname + " but the growth tracker is not made yet.  " +
                            fix};
}

void lazy_init_scale_growth_tracker(IronMlGradScaler *s, c10::Device dev) {
    if (s->growth_tracker.defined()) throw ArgumentError{"the growth tracker was made before the scale"};
    s->scale = at::full(at::IntArrayRef(), s->init_scale, at::TensorOptions().dtype(at::kFloat).device(dev));
    s->growth_tracker =
        at::full(at::IntArrayRef(), s->init_growth_tracker, at::TensorOptions().dtype(at::kInt).device(dev));
}

IronMlGradScaler::OptimizerState &state_of(IronMlGradScaler *s, IronMlOptimizer *o) {
    torch::optim::Optimizer *key = require(o)->optimizer.get();
    for (auto &st : s->per_optimizer)
        if (st.optimizer.get() == key) return st;
    s->per_optimizer.emplace_back();
    s->per_optimizer.back().optimizer = o->optimizer;
    return s->per_optimizer.back();
}

// Upstream _unscale_grads_: the gradients by device and element type,
// one _amp_foreach_non_finite_check_and_unscale_ for each, and the
// found_inf of every device that had a gradient.
std::vector<std::pair<c10::Device, at::Tensor>> unscale_grads(torch::optim::Optimizer &optimizer,
                                                              const at::Tensor &inv_scale,
                                                              const at::Tensor &found_inf, bool allow_fp16) {
    std::vector<std::pair<c10::Device, at::Tensor>> per_device_inv_scale;
    std::vector<std::pair<c10::Device, at::Tensor>> per_device_found_inf;
    struct OfDtype {
        c10::ScalarType dtype;
        std::vector<at::Tensor> grads;
    };
    std::vector<std::pair<c10::Device, std::vector<OfDtype>>> per_device_and_dtype_grads;
    torch::NoGradGuard no_grad;
    for (auto &group : optimizer.param_groups()) {
        for (auto &param : group.params()) {
            if (!param.grad().defined()) continue;
            if (!allow_fp16 && param.grad().scalar_type() == at::kHalf)
                TORCH_CHECK_VALUE(false, "Attempting to unscale FP16 gradients.");
            at::Tensor to_unscale;
            if (param.grad().is_sparse()) {
                // Values with duplicate indices are summed before the
                // check (upstream: fp16 sums can overflow).
                if (param.grad().scalar_type() == at::kHalf) param.mutable_grad() = param.grad().coalesce();
                to_unscale = param.grad()._values();
            } else {
                to_unscale = param.grad();
            }
            std::vector<OfDtype> *of_device = nullptr;
            for (auto &d : per_device_and_dtype_grads)
                if (d.first == to_unscale.device()) of_device = &d.second;
            if (!of_device) {
                per_device_and_dtype_grads.emplace_back(to_unscale.device(), std::vector<OfDtype>{});
                of_device = &per_device_and_dtype_grads.back().second;
            }
            OfDtype *of_dtype = nullptr;
            for (auto &d : *of_device)
                if (d.dtype == to_unscale.scalar_type()) of_dtype = &d;
            if (!of_dtype) {
                of_device->push_back(OfDtype{to_unscale.scalar_type(), {}});
                of_dtype = &of_device->back();
            }
            of_dtype->grads.push_back(to_unscale);
        }
    }
    for (auto &d : per_device_and_dtype_grads) {
        for (auto &g : d.second) {
            at::Tensor fi = replica(per_device_found_inf, found_inf, d.first);
            at::Tensor is = replica(per_device_inv_scale, inv_scale, d.first);
            at::_amp_foreach_non_finite_check_and_unscale_(g.grads, fi, is);
        }
    }
    return per_device_found_inf;
}

void scaler_unscale(IronMlGradScaler *s, IronMlOptimizer *o) {
    if (!s->enabled) return;
    check_scale_growth_tracker(s, "unscale");
    IronMlGradScaler::OptimizerState &state = state_of(s, o);
    TORCH_CHECK(state.stage != kUnscaled,
                "unscale() has already been called on this optimizer since the last update().");
    TORCH_CHECK(state.stage != kStepped, "unscale() is being called after step().");
    // Upstream takes the reciprocal in double: a float division can be
    // imprecise under some compile options.
    at::Tensor inv_scale = s->scale.to(at::kDouble).reciprocal().to(at::kFloat);
    at::Tensor found_inf = at::full(at::IntArrayRef(), 0.0, at::TensorOptions().dtype(at::kFloat).device(s->scale.device()));
    state.found_inf_per_device = unscale_grads(*o->optimizer, inv_scale, found_inf, false);
    state.stage = kUnscaled;
}

void optimizer_step(IronMlOptimizer *o) {
    if (o->kind == IRON_ML_OPTIM_LBFGS) throw ArgumentError{"LBFGS needs a loss closure: use step_with"};
    o->optimizer->step();
}

}  // namespace

extern "C" {

IronMlStatus iron_ml_grad_scaler_new(int32_t device_type, int64_t device_index, double init_scale,
                                     double growth_factor, double backoff_factor, int64_t growth_interval,
                                     int32_t enabled, IronMlGradScaler **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlGradScaler> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        if (device_type != IRON_ML_DEVICE_CPU && device_type != IRON_ML_DEVICE_CUDA)
            throw ArgumentError{"unknown device type " + std::to_string(device_type)};
        // Upstream disables a CUDA scaler with a warning when there is no
        // CUDA; here an enabled one is refused, as every CUDA request is.
        if (enabled) (void)device_of(device_type, device_index);
        made.reset(new IronMlGradScaler());
        made->device = device_type == IRON_ML_DEVICE_CUDA ? c10::DeviceType::CUDA : c10::DeviceType::CPU;
        made->enabled = enabled != 0;
        made->init_scale = init_scale;
        made->growth_factor = growth_factor;
        made->backoff_factor = backoff_factor;
        made->growth_interval = growth_interval;
        if (made->enabled) {
            // Upstream's two checks, as written (a NaN passes both).
            if (growth_factor <= 1.0) throw ArgumentError{"The growth factor must be > 1.0."};
            if (backoff_factor >= 1.0) throw ArgumentError{"The backoff factor must be < 1.0."};
        }
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_grad_scaler_release(IronMlGradScaler *s) {
    if (s && s->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete s;
}

IronMlStatus iron_ml_grad_scaler_scale(IronMlGradScaler *s, IronMlTensor *outputs, IronMlTensor **out,
                                       char **message) {
    if (out) *out = nullptr;
    OwnedHandle made;
    IronMlStatus st = checked(message, [&] {
        require_scaler(s);
        if (!out) throw ArgumentError{"no output slot"};
        if (!outputs) throw ArgumentError{"the outputs are not a tensor"};
        if (!outputs->tensor.defined()) throw ArgumentError{"the outputs are an undefined tensor"};
        std::lock_guard<std::mutex> hold(s->lock);
        if (!s->enabled) {
            made.reset(new_handle(outputs->tensor));
            return;
        }
        if (!s->scale.defined()) lazy_init_scale_growth_tracker(s, outputs->tensor.device());
        const at::Tensor &x = outputs->tensor;
        made.reset(new_handle(x * s->scale.to(x.device(), s->scale.scalar_type(), /*non_blocking=*/true)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_grad_scaler_unscale(IronMlGradScaler *s, IronMlOptimizer *o, char **message) {
    return checked(message, [&] {
        require_scaler(s);
        require(o);
        std::lock_guard<std::mutex> hold(s->lock);
        scaler_unscale(s, o);
    });
}

IronMlStatus iron_ml_grad_scaler_step(IronMlGradScaler *s, IronMlOptimizer *o, int32_t *stepped,
                                      char **message) {
    int32_t did = 0;
    IronMlStatus st = checked(message, [&] {
        require_scaler(s);
        require(o);
        if (!stepped) throw ArgumentError{"no output slot"};
        std::lock_guard<std::mutex> hold(s->lock);
        if (!s->enabled) {
            optimizer_step(o);
            did = 1;
            return;
        }
        check_scale_growth_tracker(s, "step");
        TORCH_CHECK(state_of(s, o).stage != kStepped, "step() has already been called since the last update().");
        if (state_of(s, o).stage == kReady) scaler_unscale(s, o);
        IronMlGradScaler::OptimizerState &state = state_of(s, o);
        if (state.found_inf_per_device.empty())
            throw ArgumentError{"No inf checks were recorded for this optimizer."};
        // Upstream _maybe_opt_step: sum(v.item() for v in ...).
        double found = 0.0;
        for (auto &f : state.found_inf_per_device) found += f.second.item<double>();
        if (found == 0.0) {
            optimizer_step(o);
            did = 1;
        }
        state.stage = kStepped;
    });
    if (st == IRON_ML_OK) *stepped = did;
    return st;
}

IronMlStatus iron_ml_grad_scaler_update(IronMlGradScaler *s, int32_t has_new_scale, double new_scale,
                                        char **message) {
    return checked(message, [&] {
        require_scaler(s);
        std::lock_guard<std::mutex> hold(s->lock);
        if (!s->enabled) return;
        check_scale_growth_tracker(s, "update");
        if (has_new_scale) {
            s->scale.fill_(new_scale);
        } else {
            // The found_inf of every optimizer and device, on the scale's
            // device, summed into the first.
            std::vector<at::Tensor> found_infs;
            for (auto &state : s->per_optimizer)
                for (auto &f : state.found_inf_per_device)
                    found_infs.push_back(
                        f.second.to(s->scale.device(), f.second.scalar_type(), /*non_blocking=*/true));
            if (found_infs.empty()) throw ArgumentError{"No inf checks were recorded prior to update."};
            at::Tensor found_inf_combined = found_infs[0];
            for (size_t i = 1; i < found_infs.size(); i++) found_inf_combined += found_infs[i];
            at::_amp_update_scale_(s->scale, s->growth_tracker, found_inf_combined, s->growth_factor,
                                   s->backoff_factor, s->growth_interval);
        }
        s->per_optimizer.clear();
    });
}

IronMlStatus iron_ml_grad_scaler_get(IronMlGradScaler *s, int32_t field, double *f, int64_t *i,
                                     char **message) {
    double fv = 0.0;
    int64_t iv = 0;
    IronMlStatus st = checked(message, [&] {
        require_scaler(s);
        if (!f || !i) throw ArgumentError{"no output slot"};
        std::lock_guard<std::mutex> hold(s->lock);
        switch (field) {
            case IRON_ML_SCALER_SCALE:
                if (!s->enabled)
                    fv = 1.0;
                else
                    fv = s->scale.defined() ? s->scale.item<double>() : s->init_scale;
                break;
            case IRON_ML_SCALER_GROWTH_TRACKER:
                if (s->enabled)
                    iv = s->growth_tracker.defined() ? s->growth_tracker.item<int64_t>() : s->init_growth_tracker;
                break;
            case IRON_ML_SCALER_GROWTH_FACTOR: fv = s->growth_factor; break;
            case IRON_ML_SCALER_BACKOFF_FACTOR: fv = s->backoff_factor; break;
            case IRON_ML_SCALER_GROWTH_INTERVAL: iv = s->growth_interval; break;
            case IRON_ML_SCALER_ENABLED: iv = s->enabled ? 1 : 0; break;
            default: throw ArgumentError{"unknown gradient scaler field " + std::to_string(field)};
        }
    });
    if (st == IRON_ML_OK) {
        *f = fv;
        *i = iv;
    }
    return st;
}

void iron_ml_grad_scaler_set(IronMlGradScaler *s, int32_t field, double f, int64_t i) {
    if (!s) return;
    std::lock_guard<std::mutex> hold(s->lock);
    switch (field) {
        case IRON_ML_SCALER_GROWTH_FACTOR: s->growth_factor = f; break;
        case IRON_ML_SCALER_BACKOFF_FACTOR: s->backoff_factor = f; break;
        case IRON_ML_SCALER_GROWTH_INTERVAL: s->growth_interval = i; break;
        default: break;
    }
}

IronMlStatus iron_ml_grad_scaler_load_state(IronMlGradScaler *s, double scale, double growth_factor,
                                            double backoff_factor, int64_t growth_interval,
                                            int64_t growth_tracker, char **message) {
    return checked(message, [&] {
        require_scaler(s);
        std::lock_guard<std::mutex> hold(s->lock);
        if (!s->enabled) return;
        s->init_scale = scale;
        if (s->scale.defined()) s->scale.fill_(scale);
        s->growth_factor = growth_factor;
        s->backoff_factor = backoff_factor;
        s->growth_interval = growth_interval;
        s->init_growth_tracker = growth_tracker;
        if (s->growth_tracker.defined()) s->growth_tracker.fill_(growth_tracker);
    });
}

}  // extern "C"
