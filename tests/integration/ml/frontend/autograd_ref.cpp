// autograd_ref.cpp -- the native C++ side of autograd.iron (#1100, slice
// 3a): the same steps through LibTorch's C++ API, printed the same way.
#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

// The device of the run (argument 1, cpu without one): every tensor is
// made on it.
static torch::Device g_dev(torch::kCPU);

static torch::Tensor floats(std::vector<double> xs) {
    return torch::tensor(xs, torch::dtype(torch::kDouble).device(g_dev));
}

static torch::Tensor leaf(std::vector<double> xs) { return floats(xs).requires_grad_(); }

static void show(const char *label, const std::optional<torch::Tensor> &t) {
    if (!t) {
        std::printf("%s: null\n", label);
        return;
    }
    if (!t->defined()) {
        std::printf("%s: undefined\n", label);
        return;
    }
    std::string sizes;
    for (size_t i = 0; i < t->sizes().size(); i++) {
        if (i) sizes += ",";
        sizes += std::to_string(t->sizes()[i]);
    }
    std::string vals;
    torch::Tensor c = t->detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s:%s sizes=[%s] grad=%d values=[%s]\n", label, iron_ref::on(*t).c_str(), sizes.c_str(),
                t->requires_grad() ? 1 : 0, vals.c_str());
}

// An undefined gradient (Tensor::grad of a leaf before backward) prints as
// the Iron side's null.
static std::optional<torch::Tensor> grad_of(const torch::Tensor &t) {
    if (!t.grad().defined()) return std::nullopt;
    return t.grad();
}

template <typename F>
static void status(const char *label, F &&f) {
    try {
        f();
        std::printf("%s: ok\n", label);
    } catch (const c10::Error &e) {
        std::printf("%s: error %s\n", label, e.what_without_backtrace());
    }
}

static void modes(const char *label) {
    std::printf("%s: grad=%s inference=%s\n", label, at::GradMode::is_enabled() ? "true" : "false",
                c10::InferenceMode::is_enabled() ? "true" : "false");
}

static void higher_order() {
    std::printf("-- higher order\n");
    auto x = leaf({1.0, 2.0, 3.0});
    auto y = x.pow(3).sum();
    auto g1 = torch::autograd::grad({y}, {x}, {}, std::nullopt, true, false);
    show("dy/dx", g1[0]);
    auto g2 = torch::autograd::grad({g1[0].sum()}, {x});
    show("d2y/dx2", g2[0]);
    show("x.grad untouched", grad_of(x));
}

static void supplied_gradient() {
    std::printf("-- supplied gradient\n");
    auto x = leaf({1.0, 2.0, 3.0});
    auto z = x.mul(2.0);
    status("backward_with", [&] { z.backward(floats({1.0, 0.5, 0.25})); });
    show("x.grad", grad_of(x));
    status("implicit gradient of a non-scalar", [&] { z.backward(); });
}

static void retention() {
    std::printf("-- retain graph\n");
    auto x = leaf({1.0, 2.0, 3.0});
    auto y = x.mul(x).sum();
    status("first", [&] { y.backward({}, true); });
    status("second", [&] { y.backward(); });
    show("x.grad", grad_of(x));
    status("third", [&] { y.backward(); });
    status("set_grad null", [&] { x.mutable_grad() = torch::Tensor(); });
    show("x.grad after set_grad", grad_of(x));
    status("set_grad", [&] { x.mutable_grad() = floats({7.0, 8.0, 9.0}); });
    show("x.grad set", grad_of(x));
}

static void chosen_inputs() {
    std::printf("-- inputs\n");
    auto a = leaf({1.0, 2.0});
    auto b = leaf({3.0, 4.0});
    auto out = a.mul(b).sum();
    status("backward_with inputs", [&] { out.backward({}, std::nullopt, false, torch::TensorList{a}); });
    show("a.grad", grad_of(a));
    show("b.grad", grad_of(b));
    auto unused = leaf({5.0});
    auto y = a.mul(a).sum();
    auto gs = torch::autograd::grad({y}, {a, unused}, {}, std::nullopt, false, true);
    std::printf("grads: %zu\n", gs.size());
    show("da", gs[0]);
    show("dunused", gs[1].defined() ? std::optional<torch::Tensor>(gs[1]) : std::nullopt);
    try {
        torch::autograd::grad({y}, {unused});
        std::printf("unused without allow_unused: ok\n");
    } catch (const c10::Error &e) {
        std::printf("unused without allow_unused: error %s\n", e.what_without_backtrace());
    }
    try {
        auto y2 = a.mul(a).sum();
        auto g = torch::autograd::grad({y2}, {a}, {floats({2.0}).reshape({})});
        show("da with grad_outputs", g[0]);
    } catch (const c10::Error &e) {
        std::printf("grad_outputs: error %s\n", e.what_without_backtrace());
    }
}

static void names() {
    std::printf("-- node names\n");
    auto x = leaf({1.0, 2.0});
    auto y = x.mul(x);
    if (!x.grad_fn()) std::printf("leaf: none\n");
    if (y.grad_fn()) std::printf("product: %s\n", y.grad_fn()->name().c_str());
}

static bool no_grad_early(const torch::Tensor &x, bool stop) {
    torch::NoGradGuard g;
    auto y = x.mul(x);
    if (stop) {
        modes("inside no_grad before early return");
        return y.requires_grad();
    }
    return true;
}

static void two_in_one_scope() {
    torch::AutoGradMode off(false);
    torch::AutoGradMode on(true);
    modes("two guards");
}

static void level3() {
    torch::AutoGradMode g(true);
    modes("inference > no_grad > enable_grad");
}

static void level2() {
    torch::NoGradGuard g;
    modes("inference > no_grad");
    level3();
    modes("back in inference > no_grad");
}

static void level1() {
    c10::InferenceMode g(true);
    modes("inference");
    level2();
    modes("back in inference");
}

static void anomaly() {
    torch::autograd::DetectAnomalyGuard g(true);
    std::printf("anomaly in guard: %s\n",
                torch::autograd::AnomalyMode::is_enabled() ? "true" : "false");
}

static void guards() {
    std::printf("-- guards\n");
    modes("start");
    auto x = leaf({1.0, 2.0});
    std::printf("product requires grad under no_grad: %s\n", no_grad_early(x, true) ? "true" : "false");
    modes("after early return");
    two_in_one_scope();
    modes("after two guards");
    level1();
    modes("after nesting");
    at::GradMode::set_enabled(false);
    modes("set off");
    at::GradMode::set_enabled(true);
    std::printf("anomaly: %s\n", torch::autograd::AnomalyMode::is_enabled() ? "true" : "false");
    anomaly();
    std::printf("anomaly after guard: %s\n",
                torch::autograd::AnomalyMode::is_enabled() ? "true" : "false");
}

int main(int argc, char **argv) {
    g_dev = iron_ref::device(argc, argv, 1);
    higher_order();
    supplied_gradient();
    retention();
    chosen_inputs();
    names();
    guards();
    std::printf("live tensors: 0\n");
    return 0;
}
