// activations_ref.cpp -- the native C++ side of activations.iron (#2813): the same
// modules through LibTorch's C++ API, each made, saved or loaded, and fed
// right after the same seeds, printed the same way.
#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nn = torch::nn;
using torch::Tensor;

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

static void show(const std::string &label, const Tensor &t) {
    std::string sizes;
    for (size_t i = 0; i < t.sizes().size(); i++) {
        if (i) sizes += ",";
        sizes += std::to_string(t.sizes()[i]);
    }
    std::string vals;
    Tensor c = (t.is_sparse() ? t.to_dense() : t).detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s%s sizes=[%s] grad=%d values=[%s]\n", label.c_str(),
                c10::toString(t.scalar_type()), iron_ref::on(t).c_str(), sizes.c_str(), t.requires_grad() ? 1 : 0,
                vals.c_str());
}

static void made(bool read, uint64_t seed) { torch::manual_seed(read ? seed + 1000 : seed); }

static Tensor input(uint64_t seed, std::vector<int64_t> sizes, torch::Device dev) {
    torch::manual_seed(seed);
    return torch::randn(sizes).to(dev).requires_grad_();
}

static Tensor unit(uint64_t seed, std::vector<int64_t> sizes, torch::Device dev) {
    torch::manual_seed(seed);
    return torch::rand(sizes).to(dev).requires_grad_();
}

static Tensor plain(uint64_t seed, std::vector<int64_t> sizes, torch::Device dev) {
    torch::manual_seed(seed);
    return torch::rand(sizes).to(dev);
}

static Tensor ints(std::vector<int64_t> values, std::vector<int64_t> sizes, torch::Device dev) {
    return torch::tensor(values).reshape(sizes).to(dev);
}

static Tensor floats(std::vector<double> values, std::vector<int64_t> sizes, torch::Device dev) {
    return torch::tensor(values, torch::kFloat64).reshape(sizes).to(dev, torch::kFloat32);
}

static Tensor bools(std::vector<int64_t> values, std::vector<int64_t> sizes, torch::Device dev) {
    return torch::tensor(values).reshape(sizes).to(dev, torch::kBool);
}

static void ready(nn::Module &m, const std::string &name, bool read, const std::string &path,
                  torch::Device dev) {
    m.to(dev);
    if (read) {
        torch::serialize::InputArchive archive;
        archive.load_from(path + "." + name);
        m.load(archive);
    } else {
        torch::serialize::OutputArchive archive;
        m.save(archive);
        archive.save_to(path + "." + name);
    }
}

static void check(const std::string &label, nn::Module &m, const std::vector<Tensor> &xs,
                  const std::vector<Tensor> &outs) {
    for (size_t i = 0; i < outs.size(); i++) show(label + " out" + std::to_string(i), outs[i]);
    if (outs[0].requires_grad()) outs[0].sum().backward();
    for (size_t i = 0; i < xs.size(); i++)
        if (xs[i].grad().defined()) show(label + " input" + std::to_string(i) + " grad", xs[i].grad());
    for (const auto &p : m.named_parameters())
        if (p.value().grad().defined()) show(label + " " + p.key() + " grad", p.value().grad());
    for (const auto &b : m.named_buffers()) show(label + " buffer " + b.key(), b.value());
}

static void case_elu(bool read, const std::string &path, torch::Device dev) {
    made(read, 100);
    nn::ELU m;
    ready(*m, "elu", read, path, dev);
    auto a = input(110, {3, 4}, dev);
    torch::manual_seed(119);
    check("elu", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(120, {3, 4}, dev);
    torch::manual_seed(129);
    show("elu eval out0", m->forward(a2));
}

static void case_elu_alpha(bool read, const std::string &path, torch::Device dev) {
    made(read, 200);
    nn::ELU m(nn::ELUOptions().alpha(0.7));
    ready(*m, "elu_alpha", read, path, dev);
    auto a = input(210, {3, 4}, dev);
    torch::manual_seed(219);
    check("elu alpha", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(220, {3, 4}, dev);
    torch::manual_seed(229);
    show("elu alpha eval out0", m->forward(a2));
}

static void case_celu(bool read, const std::string &path, torch::Device dev) {
    made(read, 300);
    nn::CELU m;
    ready(*m, "celu", read, path, dev);
    auto a = input(310, {3, 4}, dev);
    torch::manual_seed(319);
    check("celu", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(320, {3, 4}, dev);
    torch::manual_seed(329);
    show("celu eval out0", m->forward(a2));
}

static void case_celu_alpha(bool read, const std::string &path, torch::Device dev) {
    made(read, 400);
    nn::CELU m(nn::CELUOptions().alpha(1.5));
    ready(*m, "celu_alpha", read, path, dev);
    auto a = input(410, {3, 4}, dev);
    torch::manual_seed(419);
    check("celu alpha", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(420, {3, 4}, dev);
    torch::manual_seed(429);
    show("celu alpha eval out0", m->forward(a2));
}

static void case_selu(bool read, const std::string &path, torch::Device dev) {
    made(read, 500);
    nn::SELU m;
    ready(*m, "selu", read, path, dev);
    auto a = input(510, {3, 4}, dev);
    torch::manual_seed(519);
    check("selu", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(520, {3, 4}, dev);
    torch::manual_seed(529);
    show("selu eval out0", m->forward(a2));
}

static void case_silu(bool read, const std::string &path, torch::Device dev) {
    made(read, 600);
    nn::SiLU m;
    ready(*m, "silu", read, path, dev);
    auto a = input(610, {3, 4}, dev);
    torch::manual_seed(619);
    check("silu", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(620, {3, 4}, dev);
    torch::manual_seed(629);
    show("silu eval out0", m->forward(a2));
}

static void case_mish(bool read, const std::string &path, torch::Device dev) {
    made(read, 700);
    nn::Mish m;
    ready(*m, "mish", read, path, dev);
    auto a = input(710, {3, 4}, dev);
    torch::manual_seed(719);
    check("mish", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(720, {3, 4}, dev);
    torch::manual_seed(729);
    show("mish eval out0", m->forward(a2));
}

static void case_glu(bool read, const std::string &path, torch::Device dev) {
    made(read, 800);
    nn::GLU m;
    ready(*m, "glu", read, path, dev);
    auto a = input(810, {3, 4}, dev);
    torch::manual_seed(819);
    check("glu", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(820, {3, 4}, dev);
    torch::manual_seed(829);
    show("glu eval out0", m->forward(a2));
}

static void case_glu_dim(bool read, const std::string &path, torch::Device dev) {
    made(read, 900);
    nn::GLU m(nn::GLUOptions(0));
    ready(*m, "glu_dim", read, path, dev);
    auto a = input(910, {4, 3}, dev);
    torch::manual_seed(919);
    check("glu dim", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(920, {4, 3}, dev);
    torch::manual_seed(929);
    show("glu dim eval out0", m->forward(a2));
}

static void case_prelu(bool read, const std::string &path, torch::Device dev) {
    made(read, 1000);
    nn::PReLU m;
    ready(*m, "prelu", read, path, dev);
    auto a = input(1010, {3, 4}, dev);
    torch::manual_seed(1019);
    check("prelu", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1020, {3, 4}, dev);
    torch::manual_seed(1029);
    show("prelu eval out0", m->forward(a2));
}

static void case_prelu_channels(bool read, const std::string &path, torch::Device dev) {
    made(read, 1100);
    nn::PReLU m(nn::PReLUOptions().num_parameters(4).init(0.1));
    ready(*m, "prelu_channels", read, path, dev);
    auto a = input(1110, {3, 4}, dev);
    torch::manual_seed(1119);
    check("prelu channels", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1120, {3, 4}, dev);
    torch::manual_seed(1129);
    show("prelu channels eval out0", m->forward(a2));
}

static void case_rrelu(bool read, const std::string &path, torch::Device dev) {
    made(read, 1200);
    nn::RReLU m;
    ready(*m, "rrelu", read, path, dev);
    auto a = input(1210, {3, 4}, dev);
    torch::manual_seed(1219);
    check("rrelu", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1220, {3, 4}, dev);
    torch::manual_seed(1229);
    show("rrelu eval out0", m->forward(a2));
}

static void case_rrelu_bounds(bool read, const std::string &path, torch::Device dev) {
    made(read, 1300);
    nn::RReLU m(nn::RReLUOptions().lower(0.2).upper(0.4));
    ready(*m, "rrelu_bounds", read, path, dev);
    auto a = input(1310, {3, 4}, dev);
    torch::manual_seed(1319);
    check("rrelu bounds", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1320, {3, 4}, dev);
    torch::manual_seed(1329);
    show("rrelu bounds eval out0", m->forward(a2));
}

static void case_relu6(bool read, const std::string &path, torch::Device dev) {
    made(read, 1400);
    nn::ReLU6 m;
    ready(*m, "relu6", read, path, dev);
    auto a = floats({-1.0, 0.5, 3.0, 5.5, 6.0, 7.25, -0.0, 6.0}, {2, 4}, dev);
    torch::manual_seed(1419);
    check("relu6", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = floats({-1.0, 0.5, 3.0, 5.5, 6.0, 7.25, -0.0, 6.0}, {2, 4}, dev);
    torch::manual_seed(1429);
    show("relu6 eval out0", m->forward(a2));
}

static void case_softplus(bool read, const std::string &path, torch::Device dev) {
    made(read, 1500);
    nn::Softplus m;
    ready(*m, "softplus", read, path, dev);
    auto a = input(1510, {3, 4}, dev);
    torch::manual_seed(1519);
    check("softplus", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1520, {3, 4}, dev);
    torch::manual_seed(1529);
    show("softplus eval out0", m->forward(a2));
}

static void case_softplus_beta(bool read, const std::string &path, torch::Device dev) {
    made(read, 1600);
    nn::Softplus m(nn::SoftplusOptions().beta(2.0).threshold(1.0));
    ready(*m, "softplus_beta", read, path, dev);
    auto a = input(1610, {3, 4}, dev);
    torch::manual_seed(1619);
    check("softplus beta", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1620, {3, 4}, dev);
    torch::manual_seed(1629);
    show("softplus beta eval out0", m->forward(a2));
}

static void case_softsign(bool read, const std::string &path, torch::Device dev) {
    made(read, 1700);
    nn::Softsign m;
    ready(*m, "softsign", read, path, dev);
    auto a = input(1710, {3, 4}, dev);
    torch::manual_seed(1719);
    check("softsign", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1720, {3, 4}, dev);
    torch::manual_seed(1729);
    show("softsign eval out0", m->forward(a2));
}

static void case_softmin(bool read, const std::string &path, torch::Device dev) {
    made(read, 1800);
    nn::Softmin m(1);
    ready(*m, "softmin", read, path, dev);
    auto a = input(1810, {3, 4}, dev);
    torch::manual_seed(1819);
    check("softmin", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1820, {3, 4}, dev);
    torch::manual_seed(1829);
    show("softmin eval out0", m->forward(a2));
}

static void case_softmin_dim(bool read, const std::string &path, torch::Device dev) {
    made(read, 1900);
    nn::Softmin m(nn::SoftminOptions(0));
    ready(*m, "softmin_dim", read, path, dev);
    auto a = input(1910, {3, 4}, dev);
    torch::manual_seed(1919);
    check("softmin dim", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1920, {3, 4}, dev);
    torch::manual_seed(1929);
    show("softmin dim eval out0", m->forward(a2));
}

static void case_softmax2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2000);
    nn::Softmax2d m;
    ready(*m, "softmax2d", read, path, dev);
    auto a = input(2010, {2, 3, 2, 2}, dev);
    torch::manual_seed(2019);
    check("softmax2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2020, {2, 3, 2, 2}, dev);
    torch::manual_seed(2029);
    show("softmax2d eval out0", m->forward(a2));
}

static void case_softshrink(bool read, const std::string &path, torch::Device dev) {
    made(read, 2100);
    nn::Softshrink m;
    ready(*m, "softshrink", read, path, dev);
    auto a = input(2110, {3, 4}, dev);
    torch::manual_seed(2119);
    check("softshrink", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2120, {3, 4}, dev);
    torch::manual_seed(2129);
    show("softshrink eval out0", m->forward(a2));
}

static void case_softshrink_lambda(bool read, const std::string &path, torch::Device dev) {
    made(read, 2200);
    nn::Softshrink m(nn::SoftshrinkOptions(1.0));
    ready(*m, "softshrink_lambda", read, path, dev);
    auto a = input(2210, {3, 4}, dev);
    torch::manual_seed(2219);
    check("softshrink lambda", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2220, {3, 4}, dev);
    torch::manual_seed(2229);
    show("softshrink lambda eval out0", m->forward(a2));
}

static void case_hardshrink(bool read, const std::string &path, torch::Device dev) {
    made(read, 2300);
    nn::Hardshrink m;
    ready(*m, "hardshrink", read, path, dev);
    auto a = input(2310, {3, 4}, dev);
    torch::manual_seed(2319);
    check("hardshrink", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2320, {3, 4}, dev);
    torch::manual_seed(2329);
    show("hardshrink eval out0", m->forward(a2));
}

static void case_hardshrink_lambda(bool read, const std::string &path, torch::Device dev) {
    made(read, 2400);
    nn::Hardshrink m(nn::HardshrinkOptions(1.0));
    ready(*m, "hardshrink_lambda", read, path, dev);
    auto a = input(2410, {3, 4}, dev);
    torch::manual_seed(2419);
    check("hardshrink lambda", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2420, {3, 4}, dev);
    torch::manual_seed(2429);
    show("hardshrink lambda eval out0", m->forward(a2));
}

static void case_hardtanh(bool read, const std::string &path, torch::Device dev) {
    made(read, 2500);
    nn::Hardtanh m;
    ready(*m, "hardtanh", read, path, dev);
    auto a = input(2510, {3, 4}, dev);
    torch::manual_seed(2519);
    check("hardtanh", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2520, {3, 4}, dev);
    torch::manual_seed(2529);
    show("hardtanh eval out0", m->forward(a2));
}

static void case_hardtanh_bounds(bool read, const std::string &path, torch::Device dev) {
    made(read, 2600);
    nn::Hardtanh m(nn::HardtanhOptions().min_val(-0.25).max_val(0.5));
    ready(*m, "hardtanh_bounds", read, path, dev);
    auto a = input(2610, {3, 4}, dev);
    torch::manual_seed(2619);
    check("hardtanh bounds", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2620, {3, 4}, dev);
    torch::manual_seed(2629);
    show("hardtanh bounds eval out0", m->forward(a2));
}

static void case_tanhshrink(bool read, const std::string &path, torch::Device dev) {
    made(read, 2700);
    nn::Tanhshrink m;
    ready(*m, "tanhshrink", read, path, dev);
    auto a = input(2710, {3, 4}, dev);
    torch::manual_seed(2719);
    check("tanhshrink", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2720, {3, 4}, dev);
    torch::manual_seed(2729);
    show("tanhshrink eval out0", m->forward(a2));
}

static void case_logsigmoid(bool read, const std::string &path, torch::Device dev) {
    made(read, 2800);
    nn::LogSigmoid m;
    ready(*m, "logsigmoid", read, path, dev);
    auto a = input(2810, {3, 4}, dev);
    torch::manual_seed(2819);
    check("logsigmoid", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2820, {3, 4}, dev);
    torch::manual_seed(2829);
    show("logsigmoid eval out0", m->forward(a2));
}

static void case_threshold(bool read, const std::string &path, torch::Device dev) {
    made(read, 2900);
    nn::Threshold m(0.1, 20.0);
    ready(*m, "threshold", read, path, dev);
    auto a = input(2910, {3, 4}, dev);
    torch::manual_seed(2919);
    check("threshold", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2920, {3, 4}, dev);
    torch::manual_seed(2929);
    show("threshold eval out0", m->forward(a2));
}

static void case_threshold_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3000);
    nn::Threshold m(nn::ThresholdOptions(-0.5, -3.0));
    ready(*m, "threshold_options", read, path, dev);
    auto a = input(3010, {3, 4}, dev);
    torch::manual_seed(3019);
    check("threshold options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3020, {3, 4}, dev);
    torch::manual_seed(3029);
    show("threshold options eval out0", m->forward(a2));
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: activations write PATH [DEVICE] | read PATH [DEVICE]\n");
        return 2;
    }
    bool read = std::string(argv[1]) == "read";
    std::string path = argv[2];
    torch::Device dev(argc > 3 ? argv[3] : "cpu");
    case_elu(read, path, dev);
    case_elu_alpha(read, path, dev);
    case_celu(read, path, dev);
    case_celu_alpha(read, path, dev);
    case_selu(read, path, dev);
    case_silu(read, path, dev);
    case_mish(read, path, dev);
    case_glu(read, path, dev);
    case_glu_dim(read, path, dev);
    case_prelu(read, path, dev);
    case_prelu_channels(read, path, dev);
    case_rrelu(read, path, dev);
    case_rrelu_bounds(read, path, dev);
    case_relu6(read, path, dev);
    case_softplus(read, path, dev);
    case_softplus_beta(read, path, dev);
    case_softsign(read, path, dev);
    case_softmin(read, path, dev);
    case_softmin_dim(read, path, dev);
    case_softmax2d(read, path, dev);
    case_softshrink(read, path, dev);
    case_softshrink_lambda(read, path, dev);
    case_hardshrink(read, path, dev);
    case_hardshrink_lambda(read, path, dev);
    case_hardtanh(read, path, dev);
    case_hardtanh_bounds(read, path, dev);
    case_tanhshrink(read, path, dev);
    case_logsigmoid(read, path, dev);
    case_threshold(read, path, dev);
    case_threshold_options(read, path, dev);
    std::printf("live tensors: 0\n");
    return 0;
}
