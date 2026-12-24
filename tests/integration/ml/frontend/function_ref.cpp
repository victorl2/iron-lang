// function_ref.cpp -- the native C++ side of function.iron (#1100, slice
// 3e): the same hooks and custom functions through LibTorch's C++ API
// (Tensor::register_hook, torch::autograd::Function<T>), printed the same
// way.
#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

using torch::autograd::AutogradContext;
using torch::autograd::variable_list;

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
    if (!t || !t->defined()) {
        std::printf("%s: null\n", label);
        return;
    }
    std::string vals;
    torch::Tensor c = t->detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s:%s grad=%d values=[%s]\n", label, iron_ref::on(*t).c_str(), t->requires_grad() ? 1 : 0,
                vals.c_str());
}

static std::optional<torch::Tensor> grad_of(const torch::Tensor &t) {
    if (!t.grad().defined()) return std::nullopt;
    return t.grad();
}

struct Cube : torch::autograd::Function<Cube> {
    static variable_list forward(AutogradContext *ctx, at::TensorList inputs) {
        torch::Tensor x = inputs[0];
        ctx->save_for_backward({x});
        ctx->saved_data["k"] = 3.0;
        return {x.pow(3)};
    }
    static variable_list backward(AutogradContext *ctx, variable_list grads) {
        torch::Tensor x = ctx->get_saved_variables()[0];
        double k = ctx->saved_data["k"].toDouble();
        if (!grads[0].defined()) return {torch::Tensor()};
        return {x.pow(2).mul(k).mul(grads[0])};
    }
};

struct ScaleAdd : torch::autograd::Function<ScaleAdd> {
    static variable_list forward(AutogradContext *ctx, double a, at::TensorList inputs) {
        ctx->saved_data["a"] = a;
        return {inputs[0].mul(a).add(inputs[1])};
    }
    static variable_list backward(AutogradContext *ctx, variable_list grads) {
        double a = ctx->saved_data["a"].toDouble();
        torch::Tensor g = grads[0], gx, gy;
        if (g.defined()) {
            if (ctx->needs_input_grad(0)) gx = g.mul(a);
            if (ctx->needs_input_grad(1)) gy = g;
        }
        return {torch::Tensor(), gx, gy};
    }
};

struct TwoOut : torch::autograd::Function<TwoOut> {
    static variable_list forward(AutogradContext *ctx, at::TensorList inputs) {
        ctx->set_materialize_grads(false);
        return {inputs[0].mul(2), inputs[0].mul(3)};
    }
    static variable_list backward(AutogradContext *, variable_list grads) {
        double marker = grads[1].defined() ? 0.0 : 100.0;
        if (!grads[0].defined()) return {torch::Tensor()};
        return {grads[0].mul(2).add(marker)};
    }
};

struct Masked : torch::autograd::Function<Masked> {
    static variable_list forward(AutogradContext *ctx, at::TensorList inputs) {
        torch::Tensor y = inputs[0].mul(2);
        torch::Tensor m = inputs[0].gt(0).to(torch::kDouble);
        ctx->mark_non_differentiable({m});
        return {y, m};
    }
    static variable_list backward(AutogradContext *, variable_list grads) {
        if (!grads[0].defined()) return {torch::Tensor()};
        return {grads[0].mul(2)};
    }
};

struct DoubleInPlace : torch::autograd::Function<DoubleInPlace> {
    static variable_list forward(AutogradContext *ctx, at::TensorList inputs) {
        torch::Tensor x = inputs[0];
        x.mul_(2);
        ctx->mark_dirty({x});
        return {x};
    }
    static variable_list backward(AutogradContext *, variable_list grads) {
        if (!grads[0].defined()) return {torch::Tensor()};
        return {grads[0].mul(2)};
    }
};

static void hooks() {
    std::printf("-- hooks\n");
    torch::Tensor x = leaf({1.0, 2.0, 3.0});
    torch::Tensor y = x.mul(x);
    unsigned h = y.register_hook([](torch::Tensor g) { return g.mul(2); });
    std::printf("hook id: %u\n", h);
    y.sum().backward();
    show("doubled", grad_of(x));

    torch::Tensor z = leaf({1.0, 2.0});
    unsigned k = z.register_hook([](torch::Tensor g) { return g.add(1); });
    z.mul(5).sum().backward();
    show("replaced", grad_of(z));
    z.remove_hook(k);
    z.mutable_grad() = torch::Tensor();
    z.mul(5).sum().backward();
    show("removed", grad_of(z));

    torch::Tensor w = leaf({4.0});
    w.register_hook([](torch::Tensor) { return torch::Tensor(); });
    w.mul(7).sum().backward();
    show("kept", grad_of(w));
}

static void functions() {
    std::printf("-- functions\n");
    torch::Tensor x = leaf({1.0, 2.0, 3.0});
    variable_list ys = Cube::apply(at::TensorList({x}));
    show("cube", ys[0]);
    ys[0].sum().backward();
    show("cube grad", grad_of(x));
    std::printf("cube node: %s\n", ys[0].grad_fn() ? "true" : "false");

    torch::Tensor a = leaf({1.0, 2.0});
    torch::Tensor b = floats({10.0, 20.0});
    std::vector<torch::Tensor> ab = {a, b};
    variable_list s = ScaleAdd::apply(1.5, at::TensorList(ab));
    show("scale add", s[0]);
    s[0].sum().backward();
    show("scale add grad a", grad_of(a));
    show("scale add grad b", grad_of(b));

    torch::Tensor c = leaf({1.0, 2.0});
    variable_list two = TwoOut::apply(at::TensorList({c}));
    two[0].sum().backward();
    show("unmaterialized", grad_of(c));

    torch::Tensor d = leaf({-1.0, 2.0});
    variable_list m = Masked::apply(at::TensorList({d}));
    show("masked value", m[0]);
    show("masked mask", m[1]);
    m[0].sum().backward();
    show("masked grad", grad_of(d));

    torch::Tensor e = leaf({1.0, 3.0});
    torch::Tensor e2 = e.mul(1);
    variable_list dbl = DoubleInPlace::apply(at::TensorList({e2}));
    show("in place", dbl[0]);
    show("in place input", e2);
    dbl[0].sum().backward();
    show("in place grad", grad_of(e));
}

int main(int argc, char **argv) {
    g_dev = iron_ref::device(argc, argv, 1);
    hooks();
    functions();
    return 0;
}
