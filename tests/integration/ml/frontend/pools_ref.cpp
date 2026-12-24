// pools_ref.cpp -- the native C++ side of pools.iron (#2813): the same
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

static void case_adaptive_avg_pool1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 100);
    nn::AdaptiveAvgPool1d m(4);
    ready(*m, "adaptive_avg_pool1d", read, path, dev);
    auto a = input(110, {2, 3, 9}, dev);
    torch::manual_seed(119);
    check("adaptive avg pool1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(120, {2, 3, 9}, dev);
    torch::manual_seed(129);
    show("adaptive avg pool1d eval out0", m->forward(a2));
}

static void case_adaptive_avg_pool2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 200);
    nn::AdaptiveAvgPool2d m(3);
    ready(*m, "adaptive_avg_pool2d", read, path, dev);
    auto a = input(210, {2, 3, 8, 9}, dev);
    torch::manual_seed(219);
    check("adaptive avg pool2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(220, {2, 3, 8, 9}, dev);
    torch::manual_seed(229);
    show("adaptive avg pool2d eval out0", m->forward(a2));
}

static void case_adaptive_avg_pool2d_null(bool read, const std::string &path, torch::Device dev) {
    made(read, 300);
    nn::AdaptiveAvgPool2d m(nn::AdaptiveAvgPool2dOptions({std::nullopt, 4}));
    ready(*m, "adaptive_avg_pool2d_null", read, path, dev);
    auto a = input(310, {2, 3, 8, 9}, dev);
    torch::manual_seed(319);
    check("adaptive avg pool2d null", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(320, {2, 3, 8, 9}, dev);
    torch::manual_seed(329);
    show("adaptive avg pool2d null eval out0", m->forward(a2));
}

static void case_adaptive_avg_pool3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 400);
    nn::AdaptiveAvgPool3d m(nn::AdaptiveAvgPool3dOptions({2, std::nullopt, 3}));
    ready(*m, "adaptive_avg_pool3d", read, path, dev);
    auto a = input(410, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(419);
    check("adaptive avg pool3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(420, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(429);
    show("adaptive avg pool3d eval out0", m->forward(a2));
}

static void case_adaptive_max_pool1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 500);
    nn::AdaptiveMaxPool1d m(4);
    ready(*m, "adaptive_max_pool1d", read, path, dev);
    auto a = input(510, {2, 3, 9}, dev);
    torch::manual_seed(519);
    check("adaptive max pool1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(520, {2, 3, 9}, dev);
    torch::manual_seed(529);
    show("adaptive max pool1d eval out0", m->forward(a2));
}

static void case_adaptive_max_pool1d_indices(bool read, const std::string &path, torch::Device dev) {
    made(read, 600);
    nn::AdaptiveMaxPool1d m(4);
    ready(*m, "adaptive_max_pool1d_indices", read, path, dev);
    auto a = input(610, {2, 3, 9}, dev);
    torch::manual_seed(619);
    auto r = m->forward_with_indices(a);
    check("adaptive max pool1d indices", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(620, {2, 3, 9}, dev);
    torch::manual_seed(629);
    auto r2 = m->forward_with_indices(a2);
    show("adaptive max pool1d indices eval out0", std::get<0>(r2));
    show("adaptive max pool1d indices eval out1", std::get<1>(r2));
}

static void case_adaptive_max_pool2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 700);
    nn::AdaptiveMaxPool2d m(nn::AdaptiveMaxPool2dOptions({3, std::nullopt}));
    ready(*m, "adaptive_max_pool2d", read, path, dev);
    auto a = input(710, {2, 3, 8, 9}, dev);
    torch::manual_seed(719);
    check("adaptive max pool2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(720, {2, 3, 8, 9}, dev);
    torch::manual_seed(729);
    show("adaptive max pool2d eval out0", m->forward(a2));
}

static void case_adaptive_max_pool2d_indices(bool read, const std::string &path, torch::Device dev) {
    made(read, 800);
    nn::AdaptiveMaxPool2d m(3);
    ready(*m, "adaptive_max_pool2d_indices", read, path, dev);
    auto a = input(810, {2, 3, 8, 9}, dev);
    torch::manual_seed(819);
    auto r = m->forward_with_indices(a);
    check("adaptive max pool2d indices", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(820, {2, 3, 8, 9}, dev);
    torch::manual_seed(829);
    auto r2 = m->forward_with_indices(a2);
    show("adaptive max pool2d indices eval out0", std::get<0>(r2));
    show("adaptive max pool2d indices eval out1", std::get<1>(r2));
}

static void case_adaptive_max_pool3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 900);
    nn::AdaptiveMaxPool3d m(2);
    ready(*m, "adaptive_max_pool3d", read, path, dev);
    auto a = input(910, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(919);
    check("adaptive max pool3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(920, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(929);
    show("adaptive max pool3d eval out0", m->forward(a2));
}

static void case_adaptive_max_pool3d_indices(bool read, const std::string &path, torch::Device dev) {
    made(read, 1000);
    nn::AdaptiveMaxPool3d m(nn::AdaptiveMaxPool3dOptions({2, 3, std::nullopt}));
    ready(*m, "adaptive_max_pool3d_indices", read, path, dev);
    auto a = input(1010, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1019);
    auto r = m->forward_with_indices(a);
    check("adaptive max pool3d indices", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(1020, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1029);
    auto r2 = m->forward_with_indices(a2);
    show("adaptive max pool3d indices eval out0", std::get<0>(r2));
    show("adaptive max pool3d indices eval out1", std::get<1>(r2));
}

static void case_avg_pool1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1100);
    nn::AvgPool1d m(3);
    ready(*m, "avg_pool1d", read, path, dev);
    auto a = input(1110, {2, 3, 9}, dev);
    torch::manual_seed(1119);
    check("avg pool1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1120, {2, 3, 9}, dev);
    torch::manual_seed(1129);
    show("avg pool1d eval out0", m->forward(a2));
}

static void case_avg_pool1d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 1200);
    nn::AvgPool1d m(nn::AvgPool1dOptions(3).stride(2).padding(1).ceil_mode(true).count_include_pad(false));
    ready(*m, "avg_pool1d_options", read, path, dev);
    auto a = input(1210, {2, 3, 9}, dev);
    torch::manual_seed(1219);
    check("avg pool1d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1220, {2, 3, 9}, dev);
    torch::manual_seed(1229);
    show("avg pool1d options eval out0", m->forward(a2));
}

static void case_avg_pool3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1300);
    nn::AvgPool3d m(2);
    ready(*m, "avg_pool3d", read, path, dev);
    auto a = input(1310, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1319);
    check("avg pool3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1320, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1329);
    show("avg pool3d eval out0", m->forward(a2));
}

static void case_avg_pool3d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 1400);
    nn::AvgPool3d m(nn::AvgPool3dOptions({2, 3, 2}).stride({1, 2, 2}).padding({1, 1, 0}).ceil_mode(true).count_include_pad(false).divisor_override(5));
    ready(*m, "avg_pool3d_options", read, path, dev);
    auto a = input(1410, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1419);
    check("avg pool3d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1420, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1429);
    show("avg pool3d options eval out0", m->forward(a2));
}

static void case_max_pool1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1500);
    nn::MaxPool1d m(3);
    ready(*m, "max_pool1d", read, path, dev);
    auto a = input(1510, {2, 3, 9}, dev);
    torch::manual_seed(1519);
    check("max pool1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1520, {2, 3, 9}, dev);
    torch::manual_seed(1529);
    show("max pool1d eval out0", m->forward(a2));
}

static void case_max_pool1d_indices(bool read, const std::string &path, torch::Device dev) {
    made(read, 1600);
    nn::MaxPool1d m(nn::MaxPool1dOptions(3).stride(2).padding(1).dilation(2).ceil_mode(true));
    ready(*m, "max_pool1d_indices", read, path, dev);
    auto a = input(1610, {2, 3, 9}, dev);
    torch::manual_seed(1619);
    auto r = m->forward_with_indices(a);
    check("max pool1d indices", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(1620, {2, 3, 9}, dev);
    torch::manual_seed(1629);
    auto r2 = m->forward_with_indices(a2);
    show("max pool1d indices eval out0", std::get<0>(r2));
    show("max pool1d indices eval out1", std::get<1>(r2));
}

static void case_max_pool2d_indices(bool read, const std::string &path, torch::Device dev) {
    made(read, 1700);
    nn::MaxPool2d m(nn::MaxPool2dOptions({2, 3}).stride(2).padding(1));
    ready(*m, "max_pool2d_indices", read, path, dev);
    auto a = input(1710, {2, 3, 8, 9}, dev);
    torch::manual_seed(1719);
    auto r = m->forward_with_indices(a);
    check("max pool2d indices", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(1720, {2, 3, 8, 9}, dev);
    torch::manual_seed(1729);
    auto r2 = m->forward_with_indices(a2);
    show("max pool2d indices eval out0", std::get<0>(r2));
    show("max pool2d indices eval out1", std::get<1>(r2));
}

static void case_max_pool3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1800);
    nn::MaxPool3d m(2);
    ready(*m, "max_pool3d", read, path, dev);
    auto a = input(1810, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1819);
    check("max pool3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1820, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1829);
    show("max pool3d eval out0", m->forward(a2));
}

static void case_max_pool3d_indices(bool read, const std::string &path, torch::Device dev) {
    made(read, 1900);
    nn::MaxPool3d m(nn::MaxPool3dOptions({2, 3, 2}).stride({1, 2, 2}).padding({1, 1, 0}).ceil_mode(true));
    ready(*m, "max_pool3d_indices", read, path, dev);
    auto a = input(1910, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1919);
    auto r = m->forward_with_indices(a);
    check("max pool3d indices", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(1920, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(1929);
    auto r2 = m->forward_with_indices(a2);
    show("max pool3d indices eval out0", std::get<0>(r2));
    show("max pool3d indices eval out1", std::get<1>(r2));
}

static void case_max_unpool1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2000);
    nn::MaxUnpool1d m(2);
    ready(*m, "max_unpool1d", read, path, dev);
    nn::MaxPool1d pool(2);
    auto a = input(2010, {2, 3, 8}, dev);
    torch::manual_seed(2019);
    check("max unpool1d", *m, {a}, {m->forward(std::get<0>(pool->forward_with_indices(a)), std::get<1>(pool->forward_with_indices(a)))});
    m->eval();
    auto a2 = input(2020, {2, 3, 8}, dev);
    torch::manual_seed(2029);
    show("max unpool1d eval out0", m->forward(std::get<0>(pool->forward_with_indices(a2)), std::get<1>(pool->forward_with_indices(a2))));
}

static void case_max_unpool2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2100);
    nn::MaxUnpool2d m(2);
    ready(*m, "max_unpool2d", read, path, dev);
    nn::MaxPool2d pool(2);
    auto a = input(2110, {2, 3, 6, 8}, dev);
    torch::manual_seed(2119);
    check("max unpool2d", *m, {a}, {m->forward(std::get<0>(pool->forward_with_indices(a)), std::get<1>(pool->forward_with_indices(a)))});
    m->eval();
    auto a2 = input(2120, {2, 3, 6, 8}, dev);
    torch::manual_seed(2129);
    show("max unpool2d eval out0", m->forward(std::get<0>(pool->forward_with_indices(a2)), std::get<1>(pool->forward_with_indices(a2))));
}

static void case_max_unpool3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2200);
    nn::MaxUnpool3d m(2);
    ready(*m, "max_unpool3d", read, path, dev);
    nn::MaxPool3d pool(2);
    auto a = input(2210, {1, 2, 4, 6, 4}, dev);
    torch::manual_seed(2219);
    check("max unpool3d", *m, {a}, {m->forward(std::get<0>(pool->forward_with_indices(a)), std::get<1>(pool->forward_with_indices(a)))});
    m->eval();
    auto a2 = input(2220, {1, 2, 4, 6, 4}, dev);
    torch::manual_seed(2229);
    show("max unpool3d eval out0", m->forward(std::get<0>(pool->forward_with_indices(a2)), std::get<1>(pool->forward_with_indices(a2))));
}

static void case_max_pool3d_dilation(bool read, const std::string &path, torch::Device dev) {
    made(read, 2300);
    nn::MaxPool3d m(nn::MaxPool3dOptions(2).stride(1).dilation({2, 1, 3}));
    ready(*m, "max_pool3d_dilation", read, path, dev);
    auto a = input(2310, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(2319);
    check("max pool3d dilation", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2320, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(2329);
    show("max pool3d dilation eval out0", m->forward(a2));
}

static void case_max_unpool1d_stride_padding(bool read, const std::string &path, torch::Device dev) {
    made(read, 2400);
    nn::MaxUnpool1d m(nn::MaxUnpool1dOptions(3).stride(2).padding(1));
    ready(*m, "max_unpool1d_stride_padding", read, path, dev);
    nn::MaxPool1d pool(nn::MaxPool1dOptions(3).stride(2).padding(1));
    auto a = input(2410, {2, 3, 9}, dev);
    torch::manual_seed(2419);
    check("max unpool1d stride padding", *m, {a}, {m->forward(std::get<0>(pool->forward_with_indices(a)), std::get<1>(pool->forward_with_indices(a)))});
    m->eval();
    auto a2 = input(2420, {2, 3, 9}, dev);
    torch::manual_seed(2429);
    show("max unpool1d stride padding eval out0", m->forward(std::get<0>(pool->forward_with_indices(a2)), std::get<1>(pool->forward_with_indices(a2))));
}

static void case_max_unpool3d_stride_padding(bool read, const std::string &path, torch::Device dev) {
    made(read, 2500);
    nn::MaxUnpool3d m(nn::MaxUnpool3dOptions(3).stride(2).padding(1));
    ready(*m, "max_unpool3d_stride_padding", read, path, dev);
    nn::MaxPool3d pool(nn::MaxPool3dOptions(3).stride(2).padding(1));
    auto a = input(2510, {1, 2, 5, 7, 5}, dev);
    torch::manual_seed(2519);
    check("max unpool3d stride padding", *m, {a}, {m->forward(std::get<0>(pool->forward_with_indices(a)), std::get<1>(pool->forward_with_indices(a)))});
    m->eval();
    auto a2 = input(2520, {1, 2, 5, 7, 5}, dev);
    torch::manual_seed(2529);
    show("max unpool3d stride padding eval out0", m->forward(std::get<0>(pool->forward_with_indices(a2)), std::get<1>(pool->forward_with_indices(a2))));
}

static void case_max_unpool1d_size(bool read, const std::string &path, torch::Device dev) {
    made(read, 2600);
    nn::MaxUnpool1d m(nn::MaxUnpool1dOptions(2).stride(2).padding(0));
    ready(*m, "max_unpool1d_size", read, path, dev);
    nn::MaxPool1d pool(2);
    auto a = input(2610, {2, 3, 9}, dev);
    torch::manual_seed(2619);
    check("max unpool1d size", *m, {a}, {m->forward(std::get<0>(pool->forward_with_indices(a)), std::get<1>(pool->forward_with_indices(a)), std::vector<int64_t>{2, 3, 9})});
    m->eval();
    auto a2 = input(2620, {2, 3, 9}, dev);
    torch::manual_seed(2629);
    show("max unpool1d size eval out0", m->forward(std::get<0>(pool->forward_with_indices(a2)), std::get<1>(pool->forward_with_indices(a2)), std::vector<int64_t>{2, 3, 9}));
}

static void case_max_unpool2d_size(bool read, const std::string &path, torch::Device dev) {
    made(read, 2700);
    nn::MaxUnpool2d m(nn::MaxUnpool2dOptions(2).stride(2).padding(0));
    ready(*m, "max_unpool2d_size", read, path, dev);
    nn::MaxPool2d pool(2);
    auto a = input(2710, {2, 3, 7, 9}, dev);
    torch::manual_seed(2719);
    check("max unpool2d size", *m, {a}, {m->forward(std::get<0>(pool->forward_with_indices(a)), std::get<1>(pool->forward_with_indices(a)), std::vector<int64_t>{2, 3, 7, 9})});
    m->eval();
    auto a2 = input(2720, {2, 3, 7, 9}, dev);
    torch::manual_seed(2729);
    show("max unpool2d size eval out0", m->forward(std::get<0>(pool->forward_with_indices(a2)), std::get<1>(pool->forward_with_indices(a2)), std::vector<int64_t>{2, 3, 7, 9}));
}

static void case_max_unpool3d_size(bool read, const std::string &path, torch::Device dev) {
    made(read, 2800);
    nn::MaxUnpool3d m(nn::MaxUnpool3dOptions(2).stride(2).padding(0));
    ready(*m, "max_unpool3d_size", read, path, dev);
    nn::MaxPool3d pool(2);
    auto a = input(2810, {1, 2, 5, 7, 5}, dev);
    torch::manual_seed(2819);
    check("max unpool3d size", *m, {a}, {m->forward(std::get<0>(pool->forward_with_indices(a)), std::get<1>(pool->forward_with_indices(a)), std::vector<int64_t>{1, 2, 5, 7, 5})});
    m->eval();
    auto a2 = input(2820, {1, 2, 5, 7, 5}, dev);
    torch::manual_seed(2829);
    show("max unpool3d size eval out0", m->forward(std::get<0>(pool->forward_with_indices(a2)), std::get<1>(pool->forward_with_indices(a2)), std::vector<int64_t>{1, 2, 5, 7, 5}));
}

static void case_lp_pool1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2900);
    nn::LPPool1d m(2.0, 2);
    ready(*m, "lp_pool1d", read, path, dev);
    auto a = unit(2910, {2, 3, 9}, dev);
    torch::manual_seed(2919);
    check("lp pool1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = unit(2920, {2, 3, 9}, dev);
    torch::manual_seed(2929);
    show("lp pool1d eval out0", m->forward(a2));
}

static void case_lp_pool1d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3000);
    nn::LPPool1d m(nn::LPPool1dOptions(3.0, 3).stride(2).ceil_mode(true));
    ready(*m, "lp_pool1d_options", read, path, dev);
    auto a = unit(3010, {2, 3, 9}, dev);
    torch::manual_seed(3019);
    check("lp pool1d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = unit(3020, {2, 3, 9}, dev);
    torch::manual_seed(3029);
    show("lp pool1d options eval out0", m->forward(a2));
}

static void case_lp_pool2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 3100);
    nn::LPPool2d m(2.0, 2);
    ready(*m, "lp_pool2d", read, path, dev);
    auto a = unit(3110, {2, 3, 8, 9}, dev);
    torch::manual_seed(3119);
    check("lp pool2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = unit(3120, {2, 3, 8, 9}, dev);
    torch::manual_seed(3129);
    show("lp pool2d eval out0", m->forward(a2));
}

static void case_lp_pool2d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3200);
    nn::LPPool2d m(nn::LPPool2dOptions(3.0, 3).stride(2).ceil_mode(true));
    ready(*m, "lp_pool2d_options", read, path, dev);
    auto a = unit(3210, {2, 3, 8, 9}, dev);
    torch::manual_seed(3219);
    check("lp pool2d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = unit(3220, {2, 3, 8, 9}, dev);
    torch::manual_seed(3229);
    show("lp pool2d options eval out0", m->forward(a2));
}

static void case_lp_pool3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 3300);
    nn::LPPool3d m(2.0, 2);
    ready(*m, "lp_pool3d", read, path, dev);
    auto a = unit(3310, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(3319);
    check("lp pool3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = unit(3320, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(3329);
    show("lp pool3d eval out0", m->forward(a2));
}

static void case_lp_pool3d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3400);
    nn::LPPool3d m(nn::LPPool3dOptions(3.0, 3).stride(2).ceil_mode(true));
    ready(*m, "lp_pool3d_options", read, path, dev);
    auto a = unit(3410, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(3419);
    check("lp pool3d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = unit(3420, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(3429);
    show("lp pool3d options eval out0", m->forward(a2));
}

static void case_fractional_max_pool2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 3500);
    nn::FractionalMaxPool2d m(nn::FractionalMaxPool2dOptions(2).output_size(std::vector<int64_t>{4, 5}));
    ready(*m, "fractional_max_pool2d", read, path, dev);
    auto a = input(3510, {2, 3, 8, 9}, dev);
    torch::manual_seed(3519);
    check("fractional max pool2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3520, {2, 3, 8, 9}, dev);
    torch::manual_seed(3529);
    show("fractional max pool2d eval out0", m->forward(a2));
}

static void case_fractional_max_pool2d_ratio(bool read, const std::string &path, torch::Device dev) {
    made(read, 3600);
    nn::FractionalMaxPool2d m(nn::FractionalMaxPool2dOptions({2, 3}).output_ratio(0.5));
    ready(*m, "fractional_max_pool2d_ratio", read, path, dev);
    auto a = input(3610, {2, 3, 8, 9}, dev);
    torch::manual_seed(3619);
    auto r = m->forward_with_indices(a);
    check("fractional max pool2d ratio", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(3620, {2, 3, 8, 9}, dev);
    torch::manual_seed(3629);
    auto r2 = m->forward_with_indices(a2);
    show("fractional max pool2d ratio eval out0", std::get<0>(r2));
    show("fractional max pool2d ratio eval out1", std::get<1>(r2));
}

static void case_fractional_max_pool3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 3700);
    nn::FractionalMaxPool3d m(nn::FractionalMaxPool3dOptions(2).output_size(3));
    ready(*m, "fractional_max_pool3d", read, path, dev);
    auto a = input(3710, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(3719);
    check("fractional max pool3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3720, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(3729);
    show("fractional max pool3d eval out0", m->forward(a2));
}

static void case_fractional_max_pool3d_ratio(bool read, const std::string &path, torch::Device dev) {
    made(read, 3800);
    nn::FractionalMaxPool3d m(nn::FractionalMaxPool3dOptions(2).output_ratio(std::vector<double>{0.5, 0.6, 0.7}));
    ready(*m, "fractional_max_pool3d_ratio", read, path, dev);
    auto a = input(3810, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(3819);
    auto r = m->forward_with_indices(a);
    check("fractional max pool3d ratio", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(3820, {1, 2, 6, 7, 8}, dev);
    torch::manual_seed(3829);
    auto r2 = m->forward_with_indices(a2);
    show("fractional max pool3d ratio eval out0", std::get<0>(r2));
    show("fractional max pool3d ratio eval out1", std::get<1>(r2));
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: pools write PATH [DEVICE] | read PATH [DEVICE]\n");
        return 2;
    }
    bool read = std::string(argv[1]) == "read";
    std::string path = argv[2];
    torch::Device dev(argc > 3 ? argv[3] : "cpu");
    case_adaptive_avg_pool1d(read, path, dev);
    case_adaptive_avg_pool2d(read, path, dev);
    case_adaptive_avg_pool2d_null(read, path, dev);
    case_adaptive_avg_pool3d(read, path, dev);
    case_adaptive_max_pool1d(read, path, dev);
    case_adaptive_max_pool1d_indices(read, path, dev);
    case_adaptive_max_pool2d(read, path, dev);
    case_adaptive_max_pool2d_indices(read, path, dev);
    case_adaptive_max_pool3d(read, path, dev);
    case_adaptive_max_pool3d_indices(read, path, dev);
    case_avg_pool1d(read, path, dev);
    case_avg_pool1d_options(read, path, dev);
    case_avg_pool3d(read, path, dev);
    case_avg_pool3d_options(read, path, dev);
    case_max_pool1d(read, path, dev);
    case_max_pool1d_indices(read, path, dev);
    case_max_pool2d_indices(read, path, dev);
    case_max_pool3d(read, path, dev);
    case_max_pool3d_indices(read, path, dev);
    case_max_unpool1d(read, path, dev);
    case_max_unpool2d(read, path, dev);
    case_max_unpool3d(read, path, dev);
    case_max_pool3d_dilation(read, path, dev);
    case_max_unpool1d_stride_padding(read, path, dev);
    case_max_unpool3d_stride_padding(read, path, dev);
    case_max_unpool1d_size(read, path, dev);
    case_max_unpool2d_size(read, path, dev);
    case_max_unpool3d_size(read, path, dev);
    case_lp_pool1d(read, path, dev);
    case_lp_pool1d_options(read, path, dev);
    case_lp_pool2d(read, path, dev);
    case_lp_pool2d_options(read, path, dev);
    case_lp_pool3d(read, path, dev);
    case_lp_pool3d_options(read, path, dev);
    case_fractional_max_pool2d(read, path, dev);
    case_fractional_max_pool2d_ratio(read, path, dev);
    case_fractional_max_pool3d(read, path, dev);
    case_fractional_max_pool3d_ratio(read, path, dev);
    std::printf("live tensors: 0\n");
    return 0;
}
