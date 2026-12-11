// iron_ml_module_internal.h -- the frontend handle types the hand-written
// bridge files (iron_ml_frontend.cpp, iron_ml_module.cpp) and the
// generated layer entries (iron_ml_nn.cpp) share.

#ifndef IRON_ML_MODULE_INTERNAL_H
#define IRON_ML_MODULE_INTERNAL_H

#include "iron_ml_bridge_internal.h"

struct IronMlOutputArchive {
    std::atomic<int64_t> refs{1};
    torch::serialize::OutputArchive archive;
};

struct IronMlInputArchive {
    std::atomic<int64_t> refs{1};
    torch::serialize::InputArchive archive;
};

// A counted reference to a torch::nn::Module: a plain one (an Iron-defined
// model) or a built-in layer (its ModuleHolder's impl). Copies of the
// shared_ptr held elsewhere (a parent's registry) keep it alive too.
struct IronMlModule {
    std::atomic<int64_t> refs{1};
    std::shared_ptr<torch::nn::Module> module;
};

namespace iron_ml {

IronMlModule *new_module(std::shared_ptr<torch::nn::Module> m);

// The layer behind a handle as its implementation type, or an ARGUMENT
// error naming the expected layer.
template <typename Impl>
std::shared_ptr<Impl> layer_of(IronMlModule *m, const char *what) {
    if (!m || !m->module) throw ArgumentError{"the module is not a module"};
    auto p = std::dynamic_pointer_cast<Impl>(m->module);
    if (!p) throw ArgumentError{std::string("the module is not a ") + what};
    return p;
}

}  // namespace iron_ml

#endif  // IRON_ML_MODULE_INTERNAL_H
