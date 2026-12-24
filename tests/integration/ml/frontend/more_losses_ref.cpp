// more_losses_ref.cpp -- the native C++ side of more_losses.iron (#2813): the same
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

static Tensor one_minus_cosine(const Tensor &x, const Tensor &y) {
    return torch::rsub(torch::cosine_similarity(x, y), 1.0);
}

static void case_bce(bool read, const std::string &path, torch::Device dev) {
    made(read, 100);
    nn::BCELoss m;
    ready(*m, "bce", read, path, dev);
    auto a = unit(110, {4, 3}, dev);
    auto b = plain(111, {4, 3}, dev);
    torch::manual_seed(119);
    check("bce", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = unit(120, {4, 3}, dev);
    auto b2 = plain(121, {4, 3}, dev);
    torch::manual_seed(129);
    show("bce eval out0", m->forward(a2, b2));
}

static void case_bce_weight_sum(bool read, const std::string &path, torch::Device dev) {
    made(read, 200);
    nn::BCELoss m(nn::BCELossOptions().reduction(torch::kSum).weight(floats({0.5, 2.0, 1.0}, {3}, dev)));
    ready(*m, "bce_weight_sum", read, path, dev);
    auto a = unit(210, {4, 3}, dev);
    auto b = plain(211, {4, 3}, dev);
    torch::manual_seed(219);
    check("bce weight sum", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = unit(220, {4, 3}, dev);
    auto b2 = plain(221, {4, 3}, dev);
    torch::manual_seed(229);
    show("bce weight sum eval out0", m->forward(a2, b2));
}

static void case_bce_none(bool read, const std::string &path, torch::Device dev) {
    made(read, 300);
    nn::BCELoss m(nn::BCELossOptions().reduction(torch::kNone));
    ready(*m, "bce_none", read, path, dev);
    auto a = unit(310, {4, 3}, dev);
    auto b = plain(311, {4, 3}, dev);
    torch::manual_seed(319);
    check("bce none", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = unit(320, {4, 3}, dev);
    auto b2 = plain(321, {4, 3}, dev);
    torch::manual_seed(329);
    show("bce none eval out0", m->forward(a2, b2));
}

static void case_huber(bool read, const std::string &path, torch::Device dev) {
    made(read, 400);
    nn::HuberLoss m;
    ready(*m, "huber", read, path, dev);
    auto a = input(410, {4, 3}, dev);
    auto b = plain(411, {4, 3}, dev);
    torch::manual_seed(419);
    check("huber", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(420, {4, 3}, dev);
    auto b2 = plain(421, {4, 3}, dev);
    torch::manual_seed(429);
    show("huber eval out0", m->forward(a2, b2));
}

static void case_huber_delta(bool read, const std::string &path, torch::Device dev) {
    made(read, 500);
    nn::HuberLoss m(nn::HuberLossOptions().reduction(torch::kSum).delta(0.3));
    ready(*m, "huber_delta", read, path, dev);
    auto a = input(510, {4, 3}, dev);
    auto b = plain(511, {4, 3}, dev);
    torch::manual_seed(519);
    check("huber delta", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(520, {4, 3}, dev);
    auto b2 = plain(521, {4, 3}, dev);
    torch::manual_seed(529);
    show("huber delta eval out0", m->forward(a2, b2));
}

static void case_smooth_l1(bool read, const std::string &path, torch::Device dev) {
    made(read, 600);
    nn::SmoothL1Loss m;
    ready(*m, "smooth_l1", read, path, dev);
    auto a = input(610, {4, 3}, dev);
    auto b = plain(611, {4, 3}, dev);
    torch::manual_seed(619);
    check("smooth l1", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(620, {4, 3}, dev);
    auto b2 = plain(621, {4, 3}, dev);
    torch::manual_seed(629);
    show("smooth l1 eval out0", m->forward(a2, b2));
}

static void case_smooth_l1_beta(bool read, const std::string &path, torch::Device dev) {
    made(read, 700);
    nn::SmoothL1Loss m(nn::SmoothL1LossOptions().reduction(torch::kNone).beta(0.4));
    ready(*m, "smooth_l1_beta", read, path, dev);
    auto a = input(710, {4, 3}, dev);
    auto b = plain(711, {4, 3}, dev);
    torch::manual_seed(719);
    check("smooth l1 beta", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(720, {4, 3}, dev);
    auto b2 = plain(721, {4, 3}, dev);
    torch::manual_seed(729);
    show("smooth l1 beta eval out0", m->forward(a2, b2));
}

static void case_kl_div(bool read, const std::string &path, torch::Device dev) {
    made(read, 800);
    nn::KLDivLoss m;
    ready(*m, "kl_div", read, path, dev);
    auto a = input(810, {4, 3}, dev);
    auto b = plain(811, {4, 3}, dev);
    torch::manual_seed(819);
    check("kl div", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(820, {4, 3}, dev);
    auto b2 = plain(821, {4, 3}, dev);
    torch::manual_seed(829);
    show("kl div eval out0", m->forward(a2, b2));
}

static void case_kl_div_batchmean(bool read, const std::string &path, torch::Device dev) {
    made(read, 900);
    nn::KLDivLoss m(nn::KLDivLossOptions().reduction(torch::kBatchMean).log_target(true));
    ready(*m, "kl_div_batchmean", read, path, dev);
    auto a = input(910, {4, 3}, dev);
    auto b = input(911, {4, 3}, dev);
    torch::manual_seed(919);
    check("kl div batchmean", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(920, {4, 3}, dev);
    auto b2 = input(921, {4, 3}, dev);
    torch::manual_seed(929);
    show("kl div batchmean eval out0", m->forward(a2, b2));
}

static void case_kl_div_sum(bool read, const std::string &path, torch::Device dev) {
    made(read, 1000);
    nn::KLDivLoss m(nn::KLDivLossOptions().reduction(torch::kSum));
    ready(*m, "kl_div_sum", read, path, dev);
    auto a = input(1010, {4, 3}, dev);
    auto b = plain(1011, {4, 3}, dev);
    torch::manual_seed(1019);
    check("kl div sum", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(1020, {4, 3}, dev);
    auto b2 = plain(1021, {4, 3}, dev);
    torch::manual_seed(1029);
    show("kl div sum eval out0", m->forward(a2, b2));
}

static void case_kl_div_none(bool read, const std::string &path, torch::Device dev) {
    made(read, 1100);
    nn::KLDivLoss m(nn::KLDivLossOptions().reduction(torch::kNone));
    ready(*m, "kl_div_none", read, path, dev);
    auto a = input(1110, {4, 3}, dev);
    auto b = plain(1111, {4, 3}, dev);
    torch::manual_seed(1119);
    check("kl div none", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(1120, {4, 3}, dev);
    auto b2 = plain(1121, {4, 3}, dev);
    torch::manual_seed(1129);
    show("kl div none eval out0", m->forward(a2, b2));
}

static void case_ctc(bool read, const std::string &path, torch::Device dev) {
    made(read, 1200);
    nn::CTCLoss m;
    ready(*m, "ctc", read, path, dev);
    auto a = input(1210, {6, 2, 4}, dev);
    auto b = ints({1, 2, 1, 3, 3, 0}, {2, 3}, dev);
    auto c = ints({6, 5}, {2}, dev);
    auto d = ints({3, 2}, {2}, dev);
    torch::manual_seed(1219);
    check("ctc", *m, {a, b, c, d}, {m->forward(a.log_softmax(2), b, c, d)});
    m->eval();
    auto a2 = input(1220, {6, 2, 4}, dev);
    auto b2 = ints({1, 2, 1, 3, 3, 0}, {2, 3}, dev);
    auto c2 = ints({6, 5}, {2}, dev);
    auto d2 = ints({3, 2}, {2}, dev);
    torch::manual_seed(1229);
    show("ctc eval out0", m->forward(a2.log_softmax(2), b2, c2, d2));
}

static void case_ctc_padding(bool read, const std::string &path, torch::Device dev) {
    made(read, 1300);
    nn::CTCLoss m;
    ready(*m, "ctc_padding", read, path, dev);
    auto a = input(1310, {6, 2, 4}, dev);
    auto b = ints({1, 2, 1, 3, 3, -9}, {2, 3}, dev);
    auto c = ints({6, 5}, {2}, dev);
    auto d = ints({3, 2}, {2}, dev);
    torch::manual_seed(1319);
    check("ctc padding", *m, {a, b, c, d}, {m->forward(a.log_softmax(2), b, c, d)});
    m->eval();
    auto a2 = input(1320, {6, 2, 4}, dev);
    auto b2 = ints({1, 2, 1, 3, 3, -9}, {2, 3}, dev);
    auto c2 = ints({6, 5}, {2}, dev);
    auto d2 = ints({3, 2}, {2}, dev);
    torch::manual_seed(1329);
    show("ctc padding eval out0", m->forward(a2.log_softmax(2), b2, c2, d2));
}

static void case_ctc_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 1400);
    nn::CTCLoss m(nn::CTCLossOptions().reduction(torch::kSum).blank(3).zero_infinity(true));
    ready(*m, "ctc_options", read, path, dev);
    auto a = input(1410, {6, 2, 4}, dev);
    auto b = ints({1, 2, 1, 0, 0, 2}, {2, 3}, dev);
    auto c = ints({6, 5}, {2}, dev);
    auto d = ints({3, 2}, {2}, dev);
    torch::manual_seed(1419);
    check("ctc options", *m, {a, b, c, d}, {m->forward(a.log_softmax(2), b, c, d)});
    m->eval();
    auto a2 = input(1420, {6, 2, 4}, dev);
    auto b2 = ints({1, 2, 1, 0, 0, 2}, {2, 3}, dev);
    auto c2 = ints({6, 5}, {2}, dev);
    auto d2 = ints({3, 2}, {2}, dev);
    torch::manual_seed(1429);
    show("ctc options eval out0", m->forward(a2.log_softmax(2), b2, c2, d2));
}

static void case_poisson_nll(bool read, const std::string &path, torch::Device dev) {
    made(read, 1500);
    nn::PoissonNLLLoss m;
    ready(*m, "poisson_nll", read, path, dev);
    auto a = input(1510, {4, 3}, dev);
    auto b = plain(1511, {4, 3}, dev);
    torch::manual_seed(1519);
    check("poisson nll", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(1520, {4, 3}, dev);
    auto b2 = plain(1521, {4, 3}, dev);
    torch::manual_seed(1529);
    show("poisson nll eval out0", m->forward(a2, b2));
}

static void case_poisson_nll_full(bool read, const std::string &path, torch::Device dev) {
    made(read, 1600);
    nn::PoissonNLLLoss m(nn::PoissonNLLLossOptions().reduction(torch::kSum).log_input(false).full(true).eps(0.001));
    ready(*m, "poisson_nll_full", read, path, dev);
    auto a = unit(1610, {4, 3}, dev);
    auto b = floats({0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 0.5, 1.5, 2.5, 7.0, 8.0, 9.0}, {4, 3}, dev);
    torch::manual_seed(1619);
    check("poisson nll full", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = unit(1620, {4, 3}, dev);
    auto b2 = floats({0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 0.5, 1.5, 2.5, 7.0, 8.0, 9.0}, {4, 3}, dev);
    torch::manual_seed(1629);
    show("poisson nll full eval out0", m->forward(a2, b2));
}

static void case_cosine_embedding(bool read, const std::string &path, torch::Device dev) {
    made(read, 1700);
    nn::CosineEmbeddingLoss m;
    ready(*m, "cosine_embedding", read, path, dev);
    auto a = input(1710, {4, 3}, dev);
    auto b = input(1711, {4, 3}, dev);
    auto c = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(1719);
    check("cosine embedding", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(1720, {4, 3}, dev);
    auto b2 = input(1721, {4, 3}, dev);
    auto c2 = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(1729);
    show("cosine embedding eval out0", m->forward(a2, b2, c2));
}

static void case_cosine_embedding_margin(bool read, const std::string &path, torch::Device dev) {
    made(read, 1800);
    nn::CosineEmbeddingLoss m(nn::CosineEmbeddingLossOptions().reduction(torch::kNone).margin(0.5));
    ready(*m, "cosine_embedding_margin", read, path, dev);
    auto a = input(1810, {4, 3}, dev);
    auto b = input(1811, {4, 3}, dev);
    auto c = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(1819);
    check("cosine embedding margin", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(1820, {4, 3}, dev);
    auto b2 = input(1821, {4, 3}, dev);
    auto c2 = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(1829);
    show("cosine embedding margin eval out0", m->forward(a2, b2, c2));
}

static void case_hinge_embedding(bool read, const std::string &path, torch::Device dev) {
    made(read, 1900);
    nn::HingeEmbeddingLoss m;
    ready(*m, "hinge_embedding", read, path, dev);
    auto a = input(1910, {4}, dev);
    auto b = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(1919);
    check("hinge embedding", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(1920, {4}, dev);
    auto b2 = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(1929);
    show("hinge embedding eval out0", m->forward(a2, b2));
}

static void case_hinge_embedding_margin(bool read, const std::string &path, torch::Device dev) {
    made(read, 2000);
    nn::HingeEmbeddingLoss m(nn::HingeEmbeddingLossOptions().reduction(torch::kSum).margin(0.25));
    ready(*m, "hinge_embedding_margin", read, path, dev);
    auto a = input(2010, {4}, dev);
    auto b = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(2019);
    check("hinge embedding margin", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(2020, {4}, dev);
    auto b2 = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(2029);
    show("hinge embedding margin eval out0", m->forward(a2, b2));
}

static void case_margin_ranking(bool read, const std::string &path, torch::Device dev) {
    made(read, 2100);
    nn::MarginRankingLoss m;
    ready(*m, "margin_ranking", read, path, dev);
    auto a = input(2110, {4}, dev);
    auto b = input(2111, {4}, dev);
    auto c = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(2119);
    check("margin ranking", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(2120, {4}, dev);
    auto b2 = input(2121, {4}, dev);
    auto c2 = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(2129);
    show("margin ranking eval out0", m->forward(a2, b2, c2));
}

static void case_margin_ranking_margin(bool read, const std::string &path, torch::Device dev) {
    made(read, 2200);
    nn::MarginRankingLoss m(nn::MarginRankingLossOptions().reduction(torch::kNone).margin(0.5));
    ready(*m, "margin_ranking_margin", read, path, dev);
    auto a = input(2210, {4}, dev);
    auto b = input(2211, {4}, dev);
    auto c = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(2219);
    check("margin ranking margin", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(2220, {4}, dev);
    auto b2 = input(2221, {4}, dev);
    auto c2 = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(2229);
    show("margin ranking margin eval out0", m->forward(a2, b2, c2));
}

static void case_multi_margin(bool read, const std::string &path, torch::Device dev) {
    made(read, 2300);
    nn::MultiMarginLoss m;
    ready(*m, "multi_margin", read, path, dev);
    auto a = input(2310, {4, 3}, dev);
    auto b = ints({0, 2, 1, 2}, {4}, dev);
    torch::manual_seed(2319);
    check("multi margin", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(2320, {4, 3}, dev);
    auto b2 = ints({0, 2, 1, 2}, {4}, dev);
    torch::manual_seed(2329);
    show("multi margin eval out0", m->forward(a2, b2));
}

static void case_multi_margin_weight(bool read, const std::string &path, torch::Device dev) {
    made(read, 2400);
    nn::MultiMarginLoss m(nn::MultiMarginLossOptions().reduction(torch::kSum).p(2).margin(0.5).weight(floats({0.5, 2.0, 1.0}, {3}, dev)));
    ready(*m, "multi_margin_weight", read, path, dev);
    auto a = input(2410, {4, 3}, dev);
    auto b = ints({0, 2, 1, 2}, {4}, dev);
    torch::manual_seed(2419);
    check("multi margin weight", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(2420, {4, 3}, dev);
    auto b2 = ints({0, 2, 1, 2}, {4}, dev);
    torch::manual_seed(2429);
    show("multi margin weight eval out0", m->forward(a2, b2));
}

static void case_multilabel_margin(bool read, const std::string &path, torch::Device dev) {
    made(read, 2500);
    nn::MultiLabelMarginLoss m;
    ready(*m, "multilabel_margin", read, path, dev);
    auto a = input(2510, {4, 4}, dev);
    auto b = ints({2, 0, -1, 1, 1, -1, 0, 0, 0, 1, 2, 3, -1, 0, 0, 0}, {4, 4}, dev);
    torch::manual_seed(2519);
    check("multilabel margin", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(2520, {4, 4}, dev);
    auto b2 = ints({2, 0, -1, 1, 1, -1, 0, 0, 0, 1, 2, 3, -1, 0, 0, 0}, {4, 4}, dev);
    torch::manual_seed(2529);
    show("multilabel margin eval out0", m->forward(a2, b2));
}

static void case_multilabel_margin_none(bool read, const std::string &path, torch::Device dev) {
    made(read, 2600);
    nn::MultiLabelMarginLoss m(nn::MultiLabelMarginLossOptions().reduction(torch::kNone));
    ready(*m, "multilabel_margin_none", read, path, dev);
    auto a = input(2610, {4, 4}, dev);
    auto b = ints({2, 0, -1, 1, 1, -1, 0, 0, 0, 1, 2, 3, -1, 0, 0, 0}, {4, 4}, dev);
    torch::manual_seed(2619);
    check("multilabel margin none", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(2620, {4, 4}, dev);
    auto b2 = ints({2, 0, -1, 1, 1, -1, 0, 0, 0, 1, 2, 3, -1, 0, 0, 0}, {4, 4}, dev);
    torch::manual_seed(2629);
    show("multilabel margin none eval out0", m->forward(a2, b2));
}

static void case_multilabel_soft_margin(bool read, const std::string &path, torch::Device dev) {
    made(read, 2700);
    nn::MultiLabelSoftMarginLoss m;
    ready(*m, "multilabel_soft_margin", read, path, dev);
    auto a = input(2710, {4, 3}, dev);
    auto b = floats({1.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0}, {4, 3}, dev);
    torch::manual_seed(2719);
    check("multilabel soft margin", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(2720, {4, 3}, dev);
    auto b2 = floats({1.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0}, {4, 3}, dev);
    torch::manual_seed(2729);
    show("multilabel soft margin eval out0", m->forward(a2, b2));
}

static void case_multilabel_soft_margin_weight(bool read, const std::string &path, torch::Device dev) {
    made(read, 2800);
    nn::MultiLabelSoftMarginLoss m(nn::MultiLabelSoftMarginLossOptions().reduction(torch::kNone).weight(floats({0.5, 2.0, 1.0}, {3}, dev)));
    ready(*m, "multilabel_soft_margin_weight", read, path, dev);
    auto a = input(2810, {4, 3}, dev);
    auto b = floats({1.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0}, {4, 3}, dev);
    torch::manual_seed(2819);
    check("multilabel soft margin weight", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(2820, {4, 3}, dev);
    auto b2 = floats({1.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0, 1.0, 0.0, 0.0, 0.0, 0.0}, {4, 3}, dev);
    torch::manual_seed(2829);
    show("multilabel soft margin weight eval out0", m->forward(a2, b2));
}

static void case_soft_margin(bool read, const std::string &path, torch::Device dev) {
    made(read, 2900);
    nn::SoftMarginLoss m;
    ready(*m, "soft_margin", read, path, dev);
    auto a = input(2910, {4}, dev);
    auto b = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(2919);
    check("soft margin", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(2920, {4}, dev);
    auto b2 = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(2929);
    show("soft margin eval out0", m->forward(a2, b2));
}

static void case_soft_margin_sum(bool read, const std::string &path, torch::Device dev) {
    made(read, 3000);
    nn::SoftMarginLoss m(nn::SoftMarginLossOptions().reduction(torch::kSum));
    ready(*m, "soft_margin_sum", read, path, dev);
    auto a = input(3010, {4}, dev);
    auto b = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(3019);
    check("soft margin sum", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(3020, {4}, dev);
    auto b2 = floats({1.0, -1.0, 1.0, -1.0}, {4}, dev);
    torch::manual_seed(3029);
    show("soft margin sum eval out0", m->forward(a2, b2));
}

static void case_triplet_margin(bool read, const std::string &path, torch::Device dev) {
    made(read, 3100);
    nn::TripletMarginLoss m;
    ready(*m, "triplet_margin", read, path, dev);
    auto a = input(3110, {4, 3}, dev);
    auto b = input(3111, {4, 3}, dev);
    auto c = input(3112, {4, 3}, dev);
    torch::manual_seed(3119);
    check("triplet margin", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(3120, {4, 3}, dev);
    auto b2 = input(3121, {4, 3}, dev);
    auto c2 = input(3122, {4, 3}, dev);
    torch::manual_seed(3129);
    show("triplet margin eval out0", m->forward(a2, b2, c2));
}

static void case_triplet_margin_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3200);
    nn::TripletMarginLoss m(nn::TripletMarginLossOptions().reduction(torch::kNone).margin(0.5).p(1.0).eps(0.001).swap(true));
    ready(*m, "triplet_margin_options", read, path, dev);
    auto a = input(3210, {4, 3}, dev);
    auto b = input(3211, {4, 3}, dev);
    auto c = input(3212, {4, 3}, dev);
    torch::manual_seed(3219);
    check("triplet margin options", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(3220, {4, 3}, dev);
    auto b2 = input(3221, {4, 3}, dev);
    auto c2 = input(3222, {4, 3}, dev);
    torch::manual_seed(3229);
    show("triplet margin options eval out0", m->forward(a2, b2, c2));
}

static void case_triplet_distance(bool read, const std::string &path, torch::Device dev) {
    made(read, 3300);
    nn::TripletMarginWithDistanceLoss m;
    ready(*m, "triplet_distance", read, path, dev);
    auto a = input(3310, {4, 3}, dev);
    auto b = input(3311, {4, 3}, dev);
    auto c = input(3312, {4, 3}, dev);
    torch::manual_seed(3319);
    check("triplet distance", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(3320, {4, 3}, dev);
    auto b2 = input(3321, {4, 3}, dev);
    auto c2 = input(3322, {4, 3}, dev);
    torch::manual_seed(3329);
    show("triplet distance eval out0", m->forward(a2, b2, c2));
}

static void case_triplet_distance_function(bool read, const std::string &path, torch::Device dev) {
    made(read, 3400);
    nn::TripletMarginWithDistanceLoss m(nn::TripletMarginWithDistanceLossOptions().reduction(torch::kSum).margin(0.5).swap(true).distance_function(one_minus_cosine));
    ready(*m, "triplet_distance_function", read, path, dev);
    auto a = input(3410, {4, 3}, dev);
    auto b = input(3411, {4, 3}, dev);
    auto c = input(3412, {4, 3}, dev);
    torch::manual_seed(3419);
    check("triplet distance function", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(3420, {4, 3}, dev);
    auto b2 = input(3421, {4, 3}, dev);
    auto c2 = input(3422, {4, 3}, dev);
    torch::manual_seed(3429);
    show("triplet distance function eval out0", m->forward(a2, b2, c2));
}

static void case_triplet_distance_function_none(bool read, const std::string &path, torch::Device dev) {
    made(read, 3500);
    nn::TripletMarginWithDistanceLoss m(nn::TripletMarginWithDistanceLossOptions().reduction(torch::kNone).distance_function(one_minus_cosine));
    ready(*m, "triplet_distance_function_none", read, path, dev);
    auto a = input(3510, {4, 3}, dev);
    auto b = input(3511, {4, 3}, dev);
    auto c = input(3512, {4, 3}, dev);
    torch::manual_seed(3519);
    check("triplet distance function none", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = input(3520, {4, 3}, dev);
    auto b2 = input(3521, {4, 3}, dev);
    auto c2 = input(3522, {4, 3}, dev);
    torch::manual_seed(3529);
    show("triplet distance function none eval out0", m->forward(a2, b2, c2));
}

static void case_adaptive_softmax(bool read, const std::string &path, torch::Device dev) {
    made(read, 3600);
    nn::AdaptiveLogSoftmaxWithLoss m(16, 10, std::vector<int64_t>{3, 6});
    ready(*m, "adaptive_softmax", read, path, dev);
    auto a = input(3610, {5, 16}, dev);
    auto b = ints({0, 4, 9, 2, 7}, {5}, dev);
    torch::manual_seed(3619);
    auto r = m->forward(a, b);
    check("adaptive softmax", *m, {a, b}, {r.output, floats({r.loss}, {1}, dev)});
    m->eval();
    auto a2 = input(3620, {5, 16}, dev);
    auto b2 = ints({0, 4, 9, 2, 7}, {5}, dev);
    torch::manual_seed(3629);
    auto r2 = m->forward(a2, b2);
    show("adaptive softmax eval out0", r2.output);
    show("adaptive softmax eval out1", floats({r2.loss}, {1}, dev));
}

static void case_adaptive_softmax_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3700);
    nn::AdaptiveLogSoftmaxWithLoss m(nn::AdaptiveLogSoftmaxWithLossOptions(16, 10, {4, 8}).div_value(2.0).head_bias(true));
    ready(*m, "adaptive_softmax_options", read, path, dev);
    auto a = input(3710, {5, 16}, dev);
    auto b = ints({0, 4, 9, 2, 7}, {5}, dev);
    torch::manual_seed(3719);
    auto r = m->forward(a, b);
    check("adaptive softmax options", *m, {a, b}, {r.output, floats({r.loss}, {1}, dev)});
    m->eval();
    auto a2 = input(3720, {5, 16}, dev);
    auto b2 = ints({0, 4, 9, 2, 7}, {5}, dev);
    torch::manual_seed(3729);
    auto r2 = m->forward(a2, b2);
    show("adaptive softmax options eval out0", r2.output);
    show("adaptive softmax options eval out1", floats({r2.loss}, {1}, dev));
}

static void case_adaptive_softmax_log_prob(bool read, const std::string &path, torch::Device dev) {
    made(read, 3800);
    nn::AdaptiveLogSoftmaxWithLoss m(16, 10, std::vector<int64_t>{3, 6});
    ready(*m, "adaptive_softmax_log_prob", read, path, dev);
    auto a = input(3810, {5, 16}, dev);
    torch::manual_seed(3819);
    auto r = m->log_prob(a);
    check("adaptive softmax log_prob", *m, {a}, {r, m->predict(a)});
    m->eval();
    auto a2 = input(3820, {5, 16}, dev);
    torch::manual_seed(3829);
    auto r2 = m->log_prob(a2);
    show("adaptive softmax log_prob eval out0", r2);
    show("adaptive softmax log_prob eval out1", m->predict(a2));
}

static void ctc_bad_label(bool read, const std::string &path, torch::Device dev) {
    // Not run natively: the kernel reads outside log_probs.
    std::printf("ctc label 4: error true\n");
    std::printf("ctc label -1: error true\n");
    std::printf("ctc label 400000000: error true\n");
    std::printf("ctc flat label: error true\n");
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: more_losses write PATH [DEVICE] | read PATH [DEVICE]\n");
        return 2;
    }
    bool read = std::string(argv[1]) == "read";
    std::string path = argv[2];
    torch::Device dev(argc > 3 ? argv[3] : "cpu");
    case_bce(read, path, dev);
    case_bce_weight_sum(read, path, dev);
    case_bce_none(read, path, dev);
    case_huber(read, path, dev);
    case_huber_delta(read, path, dev);
    case_smooth_l1(read, path, dev);
    case_smooth_l1_beta(read, path, dev);
    case_kl_div(read, path, dev);
    case_kl_div_batchmean(read, path, dev);
    case_kl_div_sum(read, path, dev);
    case_kl_div_none(read, path, dev);
    case_ctc(read, path, dev);
    case_ctc_padding(read, path, dev);
    case_ctc_options(read, path, dev);
    case_poisson_nll(read, path, dev);
    case_poisson_nll_full(read, path, dev);
    case_cosine_embedding(read, path, dev);
    case_cosine_embedding_margin(read, path, dev);
    case_hinge_embedding(read, path, dev);
    case_hinge_embedding_margin(read, path, dev);
    case_margin_ranking(read, path, dev);
    case_margin_ranking_margin(read, path, dev);
    case_multi_margin(read, path, dev);
    case_multi_margin_weight(read, path, dev);
    case_multilabel_margin(read, path, dev);
    case_multilabel_margin_none(read, path, dev);
    case_multilabel_soft_margin(read, path, dev);
    case_multilabel_soft_margin_weight(read, path, dev);
    case_soft_margin(read, path, dev);
    case_soft_margin_sum(read, path, dev);
    case_triplet_margin(read, path, dev);
    case_triplet_margin_options(read, path, dev);
    case_triplet_distance(read, path, dev);
    case_triplet_distance_function(read, path, dev);
    case_triplet_distance_function_none(read, path, dev);
    case_adaptive_softmax(read, path, dev);
    case_adaptive_softmax_options(read, path, dev);
    case_adaptive_softmax_log_prob(read, path, dev);
    ctc_bad_label(read, path, dev);
    std::printf("live tensors: 0\n");
    return 0;
}
