// losses_ref.cpp -- the native C++ side of losses.iron (#1100): the same
// weighted losses through LibTorch's C++ API, on the same inputs, printed
// the same way.
#include <torch/torch.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nn = torch::nn;

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

static void show(const std::string &label, const torch::Tensor &t) {
    std::string sizes;
    for (size_t i = 0; i < t.sizes().size(); i++) {
        if (i) sizes += ",";
        sizes += std::to_string(t.sizes()[i]);
    }
    std::string vals;
    torch::Tensor c = t.detach().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s sizes=[%s] grad=%d values=[%s]\n", label.c_str(),
                c10::toString(t.scalar_type()), sizes.c_str(), t.requires_grad() ? 1 : 0,
                vals.c_str());
}

static torch::Tensor input(uint64_t seed, std::vector<int64_t> sizes) {
    torch::manual_seed(seed);
    return torch::randn(sizes).requires_grad_();
}

// As Ml.from_floats then to_dtype(Float32): double values rounded to float.
static torch::Tensor floats(std::vector<double> vs, std::vector<int64_t> sizes) {
    return torch::tensor(vs, torch::kDouble).reshape(sizes).to(torch::kFloat);
}

static void check(const std::string &label, nn::Module &m, const torch::Tensor &x,
                  const torch::Tensor &loss) {
    show(label + " loss", loss);
    loss.sum().backward();
    if (x.grad().defined()) show(label + " input grad", x.grad());
    for (const auto &b : m.named_buffers()) show(label + " buffer " + b.key(), b.value());
}

struct Red {
    const char *name;
    nn::BCEWithLogitsLossOptions::reduction_t bce;
    nn::CrossEntropyLossOptions::reduction_t ce;
    nn::NLLLossOptions::reduction_t nll;
};
static const Red mean{"mean", torch::kMean, torch::kMean, torch::kMean};
static const Red sum{"sum", torch::kSum, torch::kSum, torch::kSum};
static const Red none{"none", torch::kNone, torch::kNone, torch::kNone};

static torch::Tensor bce_targets() {
    return floats({0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, {8, 3});
}

static void bce() {
    auto pos_weight = floats({7, 7, 3}, {3});
    for (const Red *r : {&mean, &sum, &none}) {
        nn::BCEWithLogitsLoss m(nn::BCEWithLogitsLossOptions().reduction(r->bce).pos_weight(pos_weight));
        auto x = input(201, {8, 3});
        check(std::string("bce pos_weight ") + r->name, *m, x, m->forward(x, bce_targets()));
    }
    auto row_weight = floats({1, 0.5, 2, 1, 0.25, 1, 3, 1}, {8, 1});
    nn::BCEWithLogitsLoss both(
        nn::BCEWithLogitsLossOptions().reduction(torch::kMean).weight(row_weight).pos_weight(pos_weight));
    auto x2 = input(202, {8, 3});
    check("bce weight and pos_weight", *both, x2, both->forward(x2, bce_targets()));
    nn::BCEWithLogitsLoss only_weight(nn::BCEWithLogitsLossOptions().reduction(torch::kSum).weight(row_weight));
    auto x3 = input(203, {8, 3});
    check("bce weight", *only_weight, x3, only_weight->forward(x3, bce_targets()));
    nn::BCEWithLogitsLoss bad(nn::BCEWithLogitsLossOptions().pos_weight(floats({1, 2}, {2})));
    try {
        bad->forward(input(204, {8, 3}), bce_targets());
        std::printf("bce bad pos_weight: no error\n");
    } catch (const std::exception &) {
        std::printf("bce bad pos_weight: error\n");
    }
}

static torch::Tensor labels() {
    return torch::tensor(std::vector<int64_t>{0, 0, 2, 0, 1, 0, 0, 2, 0, 0}, torch::kLong);
}

static void cross_entropy() {
    auto weight = floats({0.2, 1.5, 1.2}, {3});
    for (const Red *r : {&mean, &sum, &none}) {
        nn::CrossEntropyLoss m(nn::CrossEntropyLossOptions().reduction(r->ce).weight(weight));
        auto x = input(211, {10, 3});
        check(std::string("cross entropy weight ") + r->name, *m, x, m->forward(x, labels()));
    }
    nn::CrossEntropyLoss m2(
        nn::CrossEntropyLossOptions().ignore_index(2).label_smoothing(0.1).weight(weight));
    auto x2 = input(212, {10, 3});
    check("cross entropy weight ignore smoothing", *m2, x2, m2->forward(x2, labels()));
    torch::manual_seed(213);
    auto probs = torch::rand({10, 3}).softmax(1);
    nn::CrossEntropyLoss m3(nn::CrossEntropyLossOptions().weight(weight));
    auto x3 = input(214, {10, 3});
    check("cross entropy weight probabilities", *m3, x3, m3->forward(x3, probs));
}

static void nll() {
    auto weight = floats({0.2, 1.5, 1.2}, {3});
    for (const Red *r : {&mean, &sum}) {
        nn::NLLLoss m(nn::NLLLossOptions().reduction(r->nll).weight(weight));
        auto x = input(221, {10, 3});
        check(std::string("nll weight ") + r->name, *m, x, m->forward(x.log_softmax(1), labels()));
    }
    nn::NLLLoss m2(nn::NLLLossOptions().ignore_index(0).weight(weight));
    auto x2 = input(222, {10, 3});
    check("nll weight ignore", *m2, x2, m2->forward(x2.log_softmax(1), labels()));
}

int main() {
    torch::set_num_threads(1);
    bce();
    cross_entropy();
    nll();
    return 0;
}
