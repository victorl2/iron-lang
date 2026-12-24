// pads_norms_ref.cpp -- the native C++ side of pads_norms.iron (#2813): the same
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

static void case_reflection_pad1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 100);
    nn::ReflectionPad1d m(2);
    ready(*m, "reflection_pad1d", read, path, dev);
    auto a = input(110, {2, 3, 6}, dev);
    torch::manual_seed(119);
    check("reflection pad1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(120, {2, 3, 6}, dev);
    torch::manual_seed(129);
    show("reflection pad1d eval out0", m->forward(a2));
}

static void case_reflection_pad1d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 200);
    nn::ReflectionPad1d m(nn::ReflectionPad1dOptions({1, 2}));
    ready(*m, "reflection_pad1d_sides", read, path, dev);
    auto a = input(210, {2, 3, 6}, dev);
    torch::manual_seed(219);
    check("reflection pad1d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(220, {2, 3, 6}, dev);
    torch::manual_seed(229);
    show("reflection pad1d sides eval out0", m->forward(a2));
}

static void case_reflection_pad2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 300);
    nn::ReflectionPad2d m(2);
    ready(*m, "reflection_pad2d", read, path, dev);
    auto a = input(310, {2, 3, 5, 6}, dev);
    torch::manual_seed(319);
    check("reflection pad2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(320, {2, 3, 5, 6}, dev);
    torch::manual_seed(329);
    show("reflection pad2d eval out0", m->forward(a2));
}

static void case_reflection_pad2d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 400);
    nn::ReflectionPad2d m(nn::ReflectionPad2dOptions({1, 2, 3, 1}));
    ready(*m, "reflection_pad2d_sides", read, path, dev);
    auto a = input(410, {2, 3, 5, 6}, dev);
    torch::manual_seed(419);
    check("reflection pad2d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(420, {2, 3, 5, 6}, dev);
    torch::manual_seed(429);
    show("reflection pad2d sides eval out0", m->forward(a2));
}

static void case_reflection_pad3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 500);
    nn::ReflectionPad3d m(2);
    ready(*m, "reflection_pad3d", read, path, dev);
    auto a = input(510, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(519);
    check("reflection pad3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(520, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(529);
    show("reflection pad3d eval out0", m->forward(a2));
}

static void case_reflection_pad3d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 600);
    nn::ReflectionPad3d m(nn::ReflectionPad3dOptions({1, 2, 3, 1, 2, 3}));
    ready(*m, "reflection_pad3d_sides", read, path, dev);
    auto a = input(610, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(619);
    check("reflection pad3d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(620, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(629);
    show("reflection pad3d sides eval out0", m->forward(a2));
}

static void case_replication_pad1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 700);
    nn::ReplicationPad1d m(2);
    ready(*m, "replication_pad1d", read, path, dev);
    auto a = input(710, {2, 3, 6}, dev);
    torch::manual_seed(719);
    check("replication pad1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(720, {2, 3, 6}, dev);
    torch::manual_seed(729);
    show("replication pad1d eval out0", m->forward(a2));
}

static void case_replication_pad1d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 800);
    nn::ReplicationPad1d m(nn::ReplicationPad1dOptions({1, 2}));
    ready(*m, "replication_pad1d_sides", read, path, dev);
    auto a = input(810, {2, 3, 6}, dev);
    torch::manual_seed(819);
    check("replication pad1d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(820, {2, 3, 6}, dev);
    torch::manual_seed(829);
    show("replication pad1d sides eval out0", m->forward(a2));
}

static void case_replication_pad2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 900);
    nn::ReplicationPad2d m(2);
    ready(*m, "replication_pad2d", read, path, dev);
    auto a = input(910, {2, 3, 5, 6}, dev);
    torch::manual_seed(919);
    check("replication pad2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(920, {2, 3, 5, 6}, dev);
    torch::manual_seed(929);
    show("replication pad2d eval out0", m->forward(a2));
}

static void case_replication_pad2d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 1000);
    nn::ReplicationPad2d m(nn::ReplicationPad2dOptions({1, 2, 3, 1}));
    ready(*m, "replication_pad2d_sides", read, path, dev);
    auto a = input(1010, {2, 3, 5, 6}, dev);
    torch::manual_seed(1019);
    check("replication pad2d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1020, {2, 3, 5, 6}, dev);
    torch::manual_seed(1029);
    show("replication pad2d sides eval out0", m->forward(a2));
}

static void case_replication_pad3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1100);
    nn::ReplicationPad3d m(2);
    ready(*m, "replication_pad3d", read, path, dev);
    auto a = input(1110, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(1119);
    check("replication pad3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1120, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(1129);
    show("replication pad3d eval out0", m->forward(a2));
}

static void case_replication_pad3d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 1200);
    nn::ReplicationPad3d m(nn::ReplicationPad3dOptions({1, 2, 3, 1, 2, 3}));
    ready(*m, "replication_pad3d_sides", read, path, dev);
    auto a = input(1210, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(1219);
    check("replication pad3d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1220, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(1229);
    show("replication pad3d sides eval out0", m->forward(a2));
}

static void case_zero_pad1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1300);
    nn::ZeroPad1d m(2);
    ready(*m, "zero_pad1d", read, path, dev);
    auto a = input(1310, {2, 3, 6}, dev);
    torch::manual_seed(1319);
    check("zero pad1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1320, {2, 3, 6}, dev);
    torch::manual_seed(1329);
    show("zero pad1d eval out0", m->forward(a2));
}

static void case_zero_pad1d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 1400);
    nn::ZeroPad1d m(nn::ZeroPad1dOptions({1, 2}));
    ready(*m, "zero_pad1d_sides", read, path, dev);
    auto a = input(1410, {2, 3, 6}, dev);
    torch::manual_seed(1419);
    check("zero pad1d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1420, {2, 3, 6}, dev);
    torch::manual_seed(1429);
    show("zero pad1d sides eval out0", m->forward(a2));
}

static void case_zero_pad2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1500);
    nn::ZeroPad2d m(2);
    ready(*m, "zero_pad2d", read, path, dev);
    auto a = input(1510, {2, 3, 5, 6}, dev);
    torch::manual_seed(1519);
    check("zero pad2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1520, {2, 3, 5, 6}, dev);
    torch::manual_seed(1529);
    show("zero pad2d eval out0", m->forward(a2));
}

static void case_zero_pad2d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 1600);
    nn::ZeroPad2d m(nn::ZeroPad2dOptions({1, 2, 3, 1}));
    ready(*m, "zero_pad2d_sides", read, path, dev);
    auto a = input(1610, {2, 3, 5, 6}, dev);
    torch::manual_seed(1619);
    check("zero pad2d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1620, {2, 3, 5, 6}, dev);
    torch::manual_seed(1629);
    show("zero pad2d sides eval out0", m->forward(a2));
}

static void case_zero_pad3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1700);
    nn::ZeroPad3d m(2);
    ready(*m, "zero_pad3d", read, path, dev);
    auto a = input(1710, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(1719);
    check("zero pad3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1720, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(1729);
    show("zero pad3d eval out0", m->forward(a2));
}

static void case_zero_pad3d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 1800);
    nn::ZeroPad3d m(nn::ZeroPad3dOptions({1, 2, 3, 1, 2, 3}));
    ready(*m, "zero_pad3d_sides", read, path, dev);
    auto a = input(1810, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(1819);
    check("zero pad3d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1820, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(1829);
    show("zero pad3d sides eval out0", m->forward(a2));
}

static void case_constant_pad1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 1900);
    nn::ConstantPad1d m(2, 1.5);
    ready(*m, "constant_pad1d", read, path, dev);
    auto a = input(1910, {2, 3, 6}, dev);
    torch::manual_seed(1919);
    check("constant pad1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1920, {2, 3, 6}, dev);
    torch::manual_seed(1929);
    show("constant pad1d eval out0", m->forward(a2));
}

static void case_constant_pad1d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 2000);
    nn::ConstantPad1d m(nn::ConstantPad1dOptions({1, 2}, -0.5));
    ready(*m, "constant_pad1d_sides", read, path, dev);
    auto a = input(2010, {2, 3, 6}, dev);
    torch::manual_seed(2019);
    check("constant pad1d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2020, {2, 3, 6}, dev);
    torch::manual_seed(2029);
    show("constant pad1d sides eval out0", m->forward(a2));
}

static void case_constant_pad2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2100);
    nn::ConstantPad2d m(2, 1.5);
    ready(*m, "constant_pad2d", read, path, dev);
    auto a = input(2110, {2, 3, 5, 6}, dev);
    torch::manual_seed(2119);
    check("constant pad2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2120, {2, 3, 5, 6}, dev);
    torch::manual_seed(2129);
    show("constant pad2d eval out0", m->forward(a2));
}

static void case_constant_pad2d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 2200);
    nn::ConstantPad2d m(nn::ConstantPad2dOptions({1, 2, 3, 1}, -0.5));
    ready(*m, "constant_pad2d_sides", read, path, dev);
    auto a = input(2210, {2, 3, 5, 6}, dev);
    torch::manual_seed(2219);
    check("constant pad2d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2220, {2, 3, 5, 6}, dev);
    torch::manual_seed(2229);
    show("constant pad2d sides eval out0", m->forward(a2));
}

static void case_constant_pad3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2300);
    nn::ConstantPad3d m(2, 1.5);
    ready(*m, "constant_pad3d", read, path, dev);
    auto a = input(2310, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(2319);
    check("constant pad3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2320, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(2329);
    show("constant pad3d eval out0", m->forward(a2));
}

static void case_constant_pad3d_sides(bool read, const std::string &path, torch::Device dev) {
    made(read, 2400);
    nn::ConstantPad3d m(nn::ConstantPad3dOptions({1, 2, 3, 1, 2, 3}, -0.5));
    ready(*m, "constant_pad3d_sides", read, path, dev);
    auto a = input(2410, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(2419);
    check("constant pad3d sides", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2420, {1, 2, 4, 5, 6}, dev);
    torch::manual_seed(2429);
    show("constant pad3d sides eval out0", m->forward(a2));
}

static void case_instance_norm1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2500);
    nn::InstanceNorm1d m(4);
    ready(*m, "instance_norm1d", read, path, dev);
    auto a = input(2510, {3, 4, 5}, dev);
    torch::manual_seed(2519);
    check("instance norm1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2520, {3, 4, 5}, dev);
    torch::manual_seed(2529);
    show("instance norm1d eval out0", m->forward(a2));
}

static void case_instance_norm1d_affine(bool read, const std::string &path, torch::Device dev) {
    made(read, 2600);
    nn::InstanceNorm1d m(nn::InstanceNorm1dOptions(4).eps(0.001).momentum(0.3).affine(true));
    ready(*m, "instance_norm1d_affine", read, path, dev);
    auto a = input(2610, {3, 4, 5}, dev);
    torch::manual_seed(2619);
    check("instance norm1d affine", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2620, {3, 4, 5}, dev);
    torch::manual_seed(2629);
    show("instance norm1d affine eval out0", m->forward(a2));
}

static void case_instance_norm1d_track(bool read, const std::string &path, torch::Device dev) {
    made(read, 2700);
    nn::InstanceNorm1d m(nn::InstanceNorm1dOptions(4).track_running_stats(true));
    ready(*m, "instance_norm1d_track", read, path, dev);
    auto a = input(2710, {3, 4, 5}, dev);
    torch::manual_seed(2719);
    check("instance norm1d track", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2720, {3, 4, 5}, dev);
    torch::manual_seed(2729);
    show("instance norm1d track eval out0", m->forward(a2));
}

static void case_instance_norm1d_stats(bool read, const std::string &path, torch::Device dev) {
    made(read, 2800);
    nn::InstanceNorm1d m(nn::InstanceNorm1dOptions(4).eps(0.001).momentum(0.3).affine(true).track_running_stats(true));
    ready(*m, "instance_norm1d_stats", read, path, dev);
    auto a = input(2810, {3, 4, 5}, dev);
    torch::manual_seed(2819);
    check("instance norm1d stats", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2820, {3, 4, 5}, dev);
    torch::manual_seed(2829);
    show("instance norm1d stats eval out0", m->forward(a2));
}

static void case_instance_norm2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 2900);
    nn::InstanceNorm2d m(4);
    ready(*m, "instance_norm2d", read, path, dev);
    auto a = input(2910, {3, 4, 3, 3}, dev);
    torch::manual_seed(2919);
    check("instance norm2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2920, {3, 4, 3, 3}, dev);
    torch::manual_seed(2929);
    show("instance norm2d eval out0", m->forward(a2));
}

static void case_instance_norm2d_affine(bool read, const std::string &path, torch::Device dev) {
    made(read, 3000);
    nn::InstanceNorm2d m(nn::InstanceNorm2dOptions(4).eps(0.001).momentum(0.3).affine(true));
    ready(*m, "instance_norm2d_affine", read, path, dev);
    auto a = input(3010, {3, 4, 3, 3}, dev);
    torch::manual_seed(3019);
    check("instance norm2d affine", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3020, {3, 4, 3, 3}, dev);
    torch::manual_seed(3029);
    show("instance norm2d affine eval out0", m->forward(a2));
}

static void case_instance_norm2d_track(bool read, const std::string &path, torch::Device dev) {
    made(read, 3100);
    nn::InstanceNorm2d m(nn::InstanceNorm2dOptions(4).track_running_stats(true));
    ready(*m, "instance_norm2d_track", read, path, dev);
    auto a = input(3110, {3, 4, 3, 3}, dev);
    torch::manual_seed(3119);
    check("instance norm2d track", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3120, {3, 4, 3, 3}, dev);
    torch::manual_seed(3129);
    show("instance norm2d track eval out0", m->forward(a2));
}

static void case_instance_norm2d_stats(bool read, const std::string &path, torch::Device dev) {
    made(read, 3200);
    nn::InstanceNorm2d m(nn::InstanceNorm2dOptions(4).eps(0.001).momentum(0.3).affine(true).track_running_stats(true));
    ready(*m, "instance_norm2d_stats", read, path, dev);
    auto a = input(3210, {3, 4, 3, 3}, dev);
    torch::manual_seed(3219);
    check("instance norm2d stats", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3220, {3, 4, 3, 3}, dev);
    torch::manual_seed(3229);
    show("instance norm2d stats eval out0", m->forward(a2));
}

static void case_instance_norm3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 3300);
    nn::InstanceNorm3d m(4);
    ready(*m, "instance_norm3d", read, path, dev);
    auto a = input(3310, {2, 4, 2, 3, 3}, dev);
    torch::manual_seed(3319);
    check("instance norm3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3320, {2, 4, 2, 3, 3}, dev);
    torch::manual_seed(3329);
    show("instance norm3d eval out0", m->forward(a2));
}

static void case_instance_norm3d_affine(bool read, const std::string &path, torch::Device dev) {
    made(read, 3400);
    nn::InstanceNorm3d m(nn::InstanceNorm3dOptions(4).eps(0.001).momentum(0.3).affine(true));
    ready(*m, "instance_norm3d_affine", read, path, dev);
    auto a = input(3410, {2, 4, 2, 3, 3}, dev);
    torch::manual_seed(3419);
    check("instance norm3d affine", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3420, {2, 4, 2, 3, 3}, dev);
    torch::manual_seed(3429);
    show("instance norm3d affine eval out0", m->forward(a2));
}

static void case_instance_norm3d_track(bool read, const std::string &path, torch::Device dev) {
    made(read, 3500);
    nn::InstanceNorm3d m(nn::InstanceNorm3dOptions(4).track_running_stats(true));
    ready(*m, "instance_norm3d_track", read, path, dev);
    auto a = input(3510, {2, 4, 2, 3, 3}, dev);
    torch::manual_seed(3519);
    check("instance norm3d track", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3520, {2, 4, 2, 3, 3}, dev);
    torch::manual_seed(3529);
    show("instance norm3d track eval out0", m->forward(a2));
}

static void case_instance_norm3d_stats(bool read, const std::string &path, torch::Device dev) {
    made(read, 3600);
    nn::InstanceNorm3d m(nn::InstanceNorm3dOptions(4).eps(0.001).momentum(0.3).affine(true).track_running_stats(true));
    ready(*m, "instance_norm3d_stats", read, path, dev);
    auto a = input(3610, {2, 4, 2, 3, 3}, dev);
    torch::manual_seed(3619);
    check("instance norm3d stats", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3620, {2, 4, 2, 3, 3}, dev);
    torch::manual_seed(3629);
    show("instance norm3d stats eval out0", m->forward(a2));
}

static void case_local_response_norm(bool read, const std::string &path, torch::Device dev) {
    made(read, 3700);
    nn::LocalResponseNorm m(3);
    ready(*m, "local_response_norm", read, path, dev);
    auto a = input(3710, {2, 5, 3, 3}, dev);
    torch::manual_seed(3719);
    check("local response norm", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3720, {2, 5, 3, 3}, dev);
    torch::manual_seed(3729);
    show("local response norm eval out0", m->forward(a2));
}

static void case_local_response_norm_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3800);
    nn::LocalResponseNorm m(nn::LocalResponseNormOptions(2).alpha(0.01).beta(0.5).k(2.0));
    ready(*m, "local_response_norm_options", read, path, dev);
    auto a = input(3810, {2, 5, 4}, dev);
    torch::manual_seed(3819);
    check("local response norm options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3820, {2, 5, 4}, dev);
    torch::manual_seed(3829);
    show("local response norm options eval out0", m->forward(a2));
}

static void case_cross_map_lrn2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 3900);
    nn::CrossMapLRN2d m(3);
    ready(*m, "cross_map_lrn2d", read, path, dev);
    auto a = input(3910, {2, 5, 3, 3}, dev);
    torch::manual_seed(3919);
    check("cross map lrn2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(3920, {2, 5, 3, 3}, dev);
    torch::manual_seed(3929);
    show("cross map lrn2d eval out0", m->forward(a2));
}

static void case_cross_map_lrn2d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 4000);
    nn::CrossMapLRN2d m(nn::CrossMapLRN2dOptions(4).alpha(0.01).beta(0.5).k(2));
    ready(*m, "cross_map_lrn2d_options", read, path, dev);
    auto a = input(4010, {2, 5, 3, 3}, dev);
    torch::manual_seed(4019);
    check("cross map lrn2d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(4020, {2, 5, 3, 3}, dev);
    torch::manual_seed(4029);
    show("cross map lrn2d options eval out0", m->forward(a2));
}

static void case_alpha_dropout(bool read, const std::string &path, torch::Device dev) {
    made(read, 4100);
    nn::AlphaDropout m;
    ready(*m, "alpha_dropout", read, path, dev);
    auto a = input(4110, {4, 6}, dev);
    torch::manual_seed(4119);
    check("alpha dropout", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(4120, {4, 6}, dev);
    torch::manual_seed(4129);
    show("alpha dropout eval out0", m->forward(a2));
}

static void case_alpha_dropout_p(bool read, const std::string &path, torch::Device dev) {
    made(read, 4200);
    nn::AlphaDropout m(0.2);
    ready(*m, "alpha_dropout_p", read, path, dev);
    auto a = input(4210, {4, 6}, dev);
    torch::manual_seed(4219);
    check("alpha dropout p", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(4220, {4, 6}, dev);
    torch::manual_seed(4229);
    show("alpha dropout p eval out0", m->forward(a2));
}

static void case_feature_alpha_dropout(bool read, const std::string &path, torch::Device dev) {
    made(read, 4300);
    nn::FeatureAlphaDropout m;
    ready(*m, "feature_alpha_dropout", read, path, dev);
    auto a = input(4310, {2, 6, 3, 3}, dev);
    torch::manual_seed(4319);
    check("feature alpha dropout", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(4320, {2, 6, 3, 3}, dev);
    torch::manual_seed(4329);
    show("feature alpha dropout eval out0", m->forward(a2));
}

static void case_feature_alpha_dropout_p(bool read, const std::string &path, torch::Device dev) {
    made(read, 4400);
    nn::FeatureAlphaDropout m(0.2);
    ready(*m, "feature_alpha_dropout_p", read, path, dev);
    auto a = input(4410, {2, 6, 3, 3}, dev);
    torch::manual_seed(4419);
    check("feature alpha dropout p", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(4420, {2, 6, 3, 3}, dev);
    torch::manual_seed(4429);
    show("feature alpha dropout p eval out0", m->forward(a2));
}

static void case_dropout3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 4500);
    nn::Dropout3d m;
    ready(*m, "dropout3d", read, path, dev);
    auto a = input(4510, {2, 6, 2, 3, 3}, dev);
    torch::manual_seed(4519);
    check("dropout3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(4520, {2, 6, 2, 3, 3}, dev);
    torch::manual_seed(4529);
    show("dropout3d eval out0", m->forward(a2));
}

static void case_dropout3d_p(bool read, const std::string &path, torch::Device dev) {
    made(read, 4600);
    nn::Dropout3d m(0.2);
    ready(*m, "dropout3d_p", read, path, dev);
    auto a = input(4610, {2, 6, 2, 3, 3}, dev);
    torch::manual_seed(4619);
    check("dropout3d p", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(4620, {2, 6, 2, 3, 3}, dev);
    torch::manual_seed(4629);
    show("dropout3d p eval out0", m->forward(a2));
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: pads_norms write PATH [DEVICE] | read PATH [DEVICE]\n");
        return 2;
    }
    bool read = std::string(argv[1]) == "read";
    std::string path = argv[2];
    torch::Device dev(argc > 3 ? argv[3] : "cpu");
    case_reflection_pad1d(read, path, dev);
    case_reflection_pad1d_sides(read, path, dev);
    case_reflection_pad2d(read, path, dev);
    case_reflection_pad2d_sides(read, path, dev);
    case_reflection_pad3d(read, path, dev);
    case_reflection_pad3d_sides(read, path, dev);
    case_replication_pad1d(read, path, dev);
    case_replication_pad1d_sides(read, path, dev);
    case_replication_pad2d(read, path, dev);
    case_replication_pad2d_sides(read, path, dev);
    case_replication_pad3d(read, path, dev);
    case_replication_pad3d_sides(read, path, dev);
    case_zero_pad1d(read, path, dev);
    case_zero_pad1d_sides(read, path, dev);
    case_zero_pad2d(read, path, dev);
    case_zero_pad2d_sides(read, path, dev);
    case_zero_pad3d(read, path, dev);
    case_zero_pad3d_sides(read, path, dev);
    case_constant_pad1d(read, path, dev);
    case_constant_pad1d_sides(read, path, dev);
    case_constant_pad2d(read, path, dev);
    case_constant_pad2d_sides(read, path, dev);
    case_constant_pad3d(read, path, dev);
    case_constant_pad3d_sides(read, path, dev);
    case_instance_norm1d(read, path, dev);
    case_instance_norm1d_affine(read, path, dev);
    case_instance_norm1d_track(read, path, dev);
    case_instance_norm1d_stats(read, path, dev);
    case_instance_norm2d(read, path, dev);
    case_instance_norm2d_affine(read, path, dev);
    case_instance_norm2d_track(read, path, dev);
    case_instance_norm2d_stats(read, path, dev);
    case_instance_norm3d(read, path, dev);
    case_instance_norm3d_affine(read, path, dev);
    case_instance_norm3d_track(read, path, dev);
    case_instance_norm3d_stats(read, path, dev);
    case_local_response_norm(read, path, dev);
    case_local_response_norm_options(read, path, dev);
    case_cross_map_lrn2d(read, path, dev);
    case_cross_map_lrn2d_options(read, path, dev);
    case_alpha_dropout(read, path, dev);
    case_alpha_dropout_p(read, path, dev);
    case_feature_alpha_dropout(read, path, dev);
    case_feature_alpha_dropout_p(read, path, dev);
    case_dropout3d(read, path, dev);
    case_dropout3d_p(read, path, dev);
    std::printf("live tensors: 0\n");
    return 0;
}
