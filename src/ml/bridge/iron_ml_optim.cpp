// iron_ml_optim.cpp -- torch::optim behind the ml module's optimizers and
// schedulers (stdlib/ml_optim.iron): upstream's own optimizer classes, so
// a step, its state and its archive are upstream's. A loss closure (LBFGS,
// or any optimizer's step_with) is an Iron function the bridge calls
// through a C function pointer on the calling thread, during the step.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <torch/optim/schedulers/reduce_on_plateau_scheduler.h>
#include <torch/optim/schedulers/step_lr.h>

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
    });
}

IronMlStatus iron_ml_optimizer_load(IronMlOptimizer *o, IronMlInputArchive *a, char **message) {
    return checked(message, [&] {
        require(o);
        if (!a) throw ArgumentError{"the archive is not an archive"};
        o->optimizer->load(a->archive);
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
