// modules_ref.cpp -- the native C++ side of modules.iron (#1100): the same
// layers, initializations and utilities through LibTorch's C++ API, each
// made and fed right after the same seeds, printed the same way.
#include <torch/torch.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

static torch::Tensor target(uint64_t seed, std::vector<int64_t> sizes) {
    torch::manual_seed(seed);
    return torch::rand(sizes);
}

static void check(const std::string &label, torch::nn::Module &m, const torch::Tensor &x,
                  const torch::Tensor &out) {
    show(label + " out", out);
    out.sum().backward();
    if (x.grad().defined()) show(label + " input grad", x.grad());
    for (const auto &p : m.named_parameters())
        if (p.value().grad().defined()) show(label + " " + p.key() + " grad", p.value().grad());
    for (const auto &b : m.named_buffers()) show(label + " buffer " + b.key(), b.value());
}

static void layers() {
    namespace nn = torch::nn;
    torch::manual_seed(1);
    nn::AvgPool2d avg(nn::AvgPool2dOptions(3).stride(2).padding(1).ceil_mode(true).count_include_pad(false));
    auto x1 = input(101, {1, 2, 5, 5});
    check("avg_pool2d", *avg, x1, avg->forward(x1));

    torch::manual_seed(2);
    nn::BatchNorm1d bn1(3);
    auto x2 = input(102, {4, 3, 5});
    check("batch_norm1d train", *bn1, x2, bn1->forward(x2));
    bn1->eval();
    show("batch_norm1d eval out", bn1->forward(input(112, {4, 3, 5})));

    torch::manual_seed(3);
    nn::BatchNorm3d bn3(nn::BatchNorm3dOptions(2).eps(0.001).momentum(std::nullopt).affine(true).track_running_stats(true));
    show("batch_norm3d first", bn3->forward(input(103, {2, 2, 3, 3, 3})));
    auto x3 = input(113, {2, 2, 3, 3, 3});
    check("batch_norm3d second", *bn3, x3, bn3->forward(x3));

    torch::manual_seed(4);
    nn::BCEWithLogitsLoss bce;
    auto x4 = input(104, {4, 3});
    check("bce_with_logits mean", *bce, x4, bce->forward(x4, target(114, {4, 3})));
    nn::BCEWithLogitsLoss bce_sum(nn::BCEWithLogitsLossOptions().reduction(torch::kSum));
    auto x4b = input(124, {4, 3});
    check("bce_with_logits sum", *bce_sum, x4b, bce_sum->forward(x4b, target(134, {4, 3})));

    torch::manual_seed(5);
    nn::Conv1d conv1(nn::Conv1dOptions(2, 4, 3).stride(2).padding(1).dilation(1).groups(2).bias(true).padding_mode(torch::kReflect));
    auto x5 = input(105, {2, 2, 7});
    check("conv1d", *conv1, x5, conv1->forward(x5));

    torch::manual_seed(6);
    nn::Conv3d conv3(2, 3, 2);
    auto x6 = input(106, {1, 2, 3, 4, 3});
    check("conv3d", *conv3, x6, conv3->forward(x6));

    torch::manual_seed(7);
    nn::Dropout2d drop(nn::Dropout2dOptions(0.5));
    auto x7 = input(107, {2, 4, 3, 3});
    torch::manual_seed(117);
    check("dropout2d train", *drop, x7, drop->forward(x7));
    drop->eval();
    show("dropout2d eval out", drop->forward(input(127, {2, 4, 3, 3})));

    torch::manual_seed(8);
    nn::GroupNorm gn(nn::GroupNormOptions(2, 4).eps(0.0001).affine(true));
    auto x8 = input(108, {2, 4, 3});
    check("group_norm", *gn, x8, gn->forward(x8));

    torch::manual_seed(9);
    nn::Identity id;
    auto x9 = input(109, {2, 3});
    check("identity", *id, x9, id->forward(x9));

    torch::manual_seed(10);
    nn::L1Loss l1;
    auto x10 = input(110, {3, 4});
    check("l1 mean", *l1, x10, l1->forward(x10, target(120, {3, 4})));
    nn::L1Loss l1_none(nn::L1LossOptions().reduction(torch::kNone));
    auto x10b = input(130, {3, 4});
    check("l1 none", *l1_none, x10b, l1_none->forward(x10b, target(140, {3, 4})));

    torch::manual_seed(11);
    nn::LeakyReLU leaky(nn::LeakyReLUOptions().negative_slope(0.1));
    auto x11 = input(111, {2, 5});
    check("leaky_relu", *leaky, x11, leaky->forward(x11));

    torch::manual_seed(12);
    nn::NLLLoss nll(nn::NLLLossOptions().reduction(torch::kMean).ignore_index(1));
    auto x12 = input(121, {4, 3});
    auto labels = torch::tensor({0, 1, 2, 1}, torch::kLong);
    check("nll", *nll, x12, nll->forward(x12.log_softmax(1), labels));

    torch::manual_seed(13);
    nn::Sigmoid sig;
    auto x13 = input(131, {2, 4});
    check("sigmoid", *sig, x13, sig->forward(x13));

    torch::manual_seed(14);
    nn::Softmax soft(1);
    auto x14 = input(141, {3, 4});
    check("softmax", *soft, x14, soft->forward(x14));
}

static void inits() {
    namespace init = torch::nn::init;
    torch::NoGradGuard no_grad;
    torch::manual_seed(21);
    show("dirac", init::dirac_(torch::zeros({4, 2, 3})));
    torch::manual_seed(22);
    show("eye", init::eye_(torch::zeros({3, 5})));
    torch::manual_seed(23);
    show("normal", init::normal_(torch::zeros({3, 4}), 0.5, 2.0));
    torch::manual_seed(24);
    show("ones", init::ones_(torch::zeros({2, 3})));
    torch::manual_seed(25);
    show("orthogonal", init::orthogonal_(torch::zeros({3, 5}), 1.5));
    torch::manual_seed(26);
    show("sparse", init::sparse_(torch::zeros({6, 3}), 0.5, 0.01));
    torch::manual_seed(27);
    show("uniform", init::uniform_(torch::zeros({3, 4}), -1.0, 2.0));
    torch::manual_seed(28);
    show("kaiming_uniform", init::kaiming_uniform_(torch::zeros({4, 6}), 0.1, torch::kFanIn, torch::kLeakyReLU));
    torch::manual_seed(29);
    show("xavier_normal", init::xavier_normal_(torch::zeros({4, 6}), 2.0));
    torch::manual_seed(30);
    show("zeros", init::zeros_(torch::ones({2, 3})));
}

static void utils() {
    torch::manual_seed(31);
    torch::nn::Linear lin(3, 2);
    auto x = input(131, {4, 3});
    lin->forward(x).sum().backward();
    auto params = lin->parameters();
    torch::nn::utils::clip_grad_value_(params, 0.5);
    for (const auto &p : lin->named_parameters())
        if (p.value().grad().defined()) show("clipped " + p.key() + " grad", p.value().grad());
    auto vec = torch::nn::utils::parameters_to_vector(params);
    show("parameters_to_vector", vec);
    torch::nn::utils::vector_to_parameters(vec.mul(-2.0), params);
    for (const auto &p : lin->named_parameters()) show("vector_to_parameters " + p.key(), p.value());
}

int main() {
    layers();
    inits();
    utils();
    return 0;
}
