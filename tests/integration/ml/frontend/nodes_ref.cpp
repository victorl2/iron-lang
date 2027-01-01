// nodes_ref.cpp -- the native C++ side of nodes.iron (#2815): hooks on
// autograd nodes (Node::add_pre_hook, add_post_hook), a hook after a
// leaf's gradient is accumulated (impl::set_post_acc_grad_hooks, what
// Tensor.register_post_accumulate_grad_hook installs) and a callback
// queued for the end of the backward (Engine::queue_callback), printed the
// same way.
#include "ref_cuda.h"

#include <torch/csrc/autograd/engine.h>
#include <torch/csrc/autograd/function_hook.h>
#include <torch/csrc/autograd/utils/lambda_post_hook.h>
#include <torch/csrc/autograd/variable.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using torch::autograd::variable_list;

static torch::Device g_dev(torch::kCPU);

static torch::Tensor leaf(std::vector<double> xs) {
    return torch::tensor(xs, torch::dtype(torch::kDouble).device(g_dev)).requires_grad_();
}

static void show(const std::string &label, const torch::Tensor &t) {
    if (!t.defined()) {
        std::printf("%s: null\n", label.c_str());
        return;
    }
    std::string vals;
    torch::Tensor c = t.detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        uint64_t b;
        std::memcpy(&b, &c.data_ptr<double>()[i], sizeof b);
        if (i) vals += " ";
        vals += std::to_string(b);
    }
    std::printf("%s:%s values=[%s]\n", label.c_str(), iron_ref::on(t).c_str(), vals.c_str());
}

static void show_all(const std::string &label, const variable_list &ts) {
    for (size_t i = 0; i < ts.size(); i++) show(label + " " + std::to_string(i), ts[i]);
}

struct Pre : torch::autograd::FunctionPreHook {
    std::function<variable_list(const variable_list &)> fn;
    explicit Pre(std::function<variable_list(const variable_list &)> f) : fn(std::move(f)) {}
    variable_list operator()(const variable_list &gs) override { return fn(gs); }
};

struct Post : torch::autograd::PostAccumulateGradHook {
    std::function<void(const torch::Tensor &)> fn;
    explicit Post(std::function<void(const torch::Tensor &)> f) : fn(std::move(f)) {}
    void operator()(const torch::Tensor &t) override { fn(t); }
};

using torch::autograd::utils::LambdaPostHook;

int main(int argc, char **argv) {
    if (argc > 1) g_dev = torch::Device(argv[1]);
    {
        torch::Tensor a = leaf({1.5, -2.25, 0.1}), b = leaf({3.0, 0.7, -1.3});
        torch::Tensor y = a * b;
        torch::Tensor z = (y.sin() * a).sum();
        std::printf("name %s\n", y.grad_fn()->name().c_str());
        for (const auto &e : z.grad_fn()->next_edges())
            std::printf("next %s\n", e.function ? e.function->name().c_str() : "null");
        torch::Tensor twice = y * 2.0;
        for (const auto &e : twice.grad_fn()->next_edges())
            std::printf("next %s\n", e.function ? e.function->name().c_str() : "null");
        y.grad_fn()->add_pre_hook(std::make_unique<Pre>([](const variable_list &gs) -> variable_list {
            show_all("pre", gs);
            return {gs[0] * 0.3};
        }));
        y.grad_fn()->add_pre_hook(std::make_unique<Pre>([](const variable_list &gs) {
            show_all("pre second", gs);
            return gs;
        }));
        y.grad_fn()->add_post_hook(std::make_unique<LambdaPostHook>(
            [](const variable_list &outs, const variable_list &ins) -> variable_list {
                show_all("post computed", outs);
                show_all("post given", ins);
                return {outs[0] * 7.0, outs[1] / 3.0};
            }));
        y.grad_fn()->add_post_hook(std::make_unique<LambdaPostHook>(
            [](const variable_list &outs, const variable_list &) {
                show_all("post second", outs);
                return outs;
            }));
        z.backward();
        show("a.grad", a.grad());
        show("b.grad", b.grad());
    }
    {
        // An input without a gradient is an undefined one.
        torch::Tensor a = leaf({0.3, 0.9});
        torch::Tensor c = torch::tensor({2.0, 5.0}, torch::dtype(torch::kDouble).device(g_dev));
        torch::Tensor y = a * c;
        y.grad_fn()->add_post_hook(std::make_unique<LambdaPostHook>(
            [](const variable_list &outs, const variable_list &) {
                show_all("one input", outs);
                return outs;
            }));
        y.sum().backward();
        show("a.grad", a.grad());
    }
    {
        // Two backwards: the hook sees the accumulated total, and steps.
        torch::Tensor w = leaf({0.1, 0.2, 0.3});
        torch::autograd::impl::set_post_acc_grad_hooks(w, std::make_unique<Post>([](const torch::Tensor &t) {
            show("accumulated", t.grad());
            torch::NoGradGuard no_grad;
            t.add_(t.grad(), -0.1);
        }));
        for (int i = 0; i < 2; i++) {
            (w.exp() * w).sum().backward();
            show("w", w);
        }
        w.mutable_grad() = torch::Tensor();
        torch::autograd::grad({w.sin().sum()}, {w});
        show("after grad", w.grad());
    }
    {
        // A backward inside the hook accumulates into the same leaf.
        torch::Tensor w = leaf({0.4, 0.5});
        int runs = 0;
        torch::autograd::impl::set_post_acc_grad_hooks(w, std::make_unique<Post>([&runs](const torch::Tensor &t) {
            show("nested", t.grad());
            if (runs++) return;
            at::AutoGradMode on(true);
            t.cos().sum().backward();
            show("after nested", t.grad());
        }));
        w.sin().sum().backward();
        show("w.grad", w.grad());
    }
    {
        // Callbacks run after every gradient is there, in order.
        torch::Tensor p = leaf({2.0}), q = leaf({4.0});
        torch::Tensor y = p * q;
        y.register_hook([p, q](const torch::Tensor &) {
            auto &engine = torch::autograd::Engine::get_default_engine();
            show("in hook", p.grad());
            engine.queue_callback([p] { show("first callback", p.grad()); });
            engine.queue_callback([q] { show("second callback", q.grad()); });
        });
        (y * y).sum().backward();
        std::printf("backward returned\n");
    }
    return 0;
}
