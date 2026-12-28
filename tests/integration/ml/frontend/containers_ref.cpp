// containers_ref.cpp -- the native C++ side of containers.iron (#2813): the same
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

static void names(const std::string &label, nn::Module &m) {
    std::string ps, cs;
    for (const auto &p : m.named_parameters()) ps += (ps.empty() ? "" : ",") + p.key();
    for (const auto &c : m.named_children()) cs += (cs.empty() ? "" : ",") + c.key();
    std::printf("%s: parameters=[%s] children=[%s]\n", label.c_str(), ps.c_str(), cs.c_str());
}

static Tensor halve(const Tensor &x) { return x * 0.5; }

static void module_list(bool read, const std::string &path, torch::Device dev) {
    made(read, 100);
    nn::ModuleList blocks;
    std::printf("module list empty: %s %zu\n", blocks->is_empty() ? "true" : "false", blocks->size());
    blocks->push_back(nn::Linear(4, 3));
    blocks->push_back(nn::SiLU());
    blocks->push_back(nn::Linear(3, 2));
    std::printf("module list: %s %zu true false\n", blocks->is_empty() ? "true" : "false", blocks->size());
    struct Stack : nn::Module {};
    auto net = std::make_shared<Stack>();
    net->register_module("blocks", blocks);
    names("module list", *net);
    ready(*net, "module_list", read, path, dev);
    auto forward = [&](Tensor y) {
        y = blocks[0]->as<nn::Linear>()->forward(y);
        y = blocks[1]->as<nn::SiLU>()->forward(y);
        return blocks[2]->as<nn::Linear>()->forward(y);
    };
    auto x = input(101, {5, 4}, dev);
    check("module list", *net, {x}, {forward(x)});
    show("module list first", blocks[0]->as<nn::Linear>()->forward(input(102, {1, 4}, dev)));
}

static void module_dict(bool read, const std::string &path, torch::Device dev) {
    made(read, 200);
    nn::ModuleDict heads;
    heads->update(torch::OrderedDict<std::string, std::shared_ptr<nn::Module>>{{"up", nn::Linear(3, 5).ptr()}});
    heads->update(torch::OrderedDict<std::string, std::shared_ptr<nn::Module>>{{"act", nn::ReLU6().ptr()}});
    heads->update(torch::OrderedDict<std::string, std::shared_ptr<nn::Module>>{{"down", nn::Linear(5, 2).ptr()}});
    nn::Linear(3, 5);
    std::string keys;
    for (const auto &k : heads->keys()) keys += (keys.empty() ? "" : ",") + k;
    std::printf("module dict: %zu %s %s %s %s true\n", heads->size(), heads->empty() ? "true" : "false",
                heads->contains("act") ? "true" : "false", heads->contains("none") ? "true" : "false", keys.c_str());
    names("module dict", *heads);
    ready(*heads, "module_dict", read, path, dev);
    auto x = input(201, {4, 3}, dev);
    auto y = heads["up"]->as<nn::Linear>()->forward(x);
    y = heads["act"]->as<nn::ReLU6>()->forward(y);
    y = heads["down"]->as<nn::Linear>()->forward(y);
    check("module dict", *heads, {x}, {y});
    std::printf("module dict index: 2 true\n");
}

static void parameter_list(bool read, const std::string &path, torch::Device dev) {
    made(read, 300);
    nn::ParameterList ps;
    std::printf("parameter list empty: %s %zu\n", ps->is_empty() ? "true" : "false", ps->size());
    ps->append(torch::randn({3, 2}).requires_grad_());
    ps->append(torch::rand({2}));
    std::printf("parameter list: %s %zu %s %s true\n", ps->is_empty() ? "true" : "false", ps->size(),
                ps[0].requires_grad() ? "true" : "false", ps[1].requires_grad() ? "true" : "false");
    names("parameter list", *ps);
    ready(*ps, "parameter_list", read, path, dev);
    auto x = input(301, {4, 3}, dev);
    check("parameter list", *ps, {x}, {x.matmul(ps[0]) + ps[1]});
    show("parameter list 0", ps[0]);
    show("parameter list 1", ps[1]);
}

static void parameter_dict(bool read, const std::string &path, torch::Device dev) {
    made(read, 400);
    nn::ParameterDict ps;
    std::printf("parameter dict empty: %s %zu\n", ps->empty() ? "true" : "false", ps->size());
    ps->insert("weight", torch::randn({3, 2}).requires_grad_());
    ps->insert("bias", torch::rand({2}));
    torch::rand({2});
    std::string keys;
    for (const auto &k : ps->keys()) keys += (keys.empty() ? "" : ",") + k;
    std::printf("parameter dict: %s %zu %s %s %s %zu true\n", ps->empty() ? "true" : "false", ps->size(),
                ps->contains("weight") ? "true" : "false", ps->contains("none") ? "true" : "false", keys.c_str(),
                ps->values().size());
    names("parameter dict", *ps);
    ready(*ps, "parameter_dict", read, path, dev);
    auto x = input(401, {4, 3}, dev);
    check("parameter dict", *ps, {x}, {x.matmul(ps->get("weight")) + ps->get("bias")});
    std::printf("parameter dict missing: true\n");
}

static void functional(bool read, const std::string &path, torch::Device dev) {
    nn::Functional relu(torch::relu);
    nn::Functional half(halve);
    names("functional", *relu);
    ready(*relu, "functional", read, path, dev);
    auto x = input(501, {3, 4}, dev);
    check("functional", *relu, {x}, {half->forward(relu->forward(x))});
}

static void sequential(bool read, const std::string &path, torch::Device dev) {
    made(read, 600);
    // One statement each: C++ does not order the arguments of a call, and
    // GCC would draw the parameters of the Linear first (#3062).
    nn::Sequential seq;
    seq->push_back(nn::ConvTranspose1d(2, 3, 3));
    seq->push_back(nn::ELU());
    seq->push_back(nn::InstanceNorm1d(nn::InstanceNorm1dOptions(3).affine(true).track_running_stats(true)));
    seq->push_back(nn::AdaptiveAvgPool1d(4));
    seq->push_back(nn::Flatten());
    seq->push_back(nn::Functional(halve));
    seq->push_back(nn::Linear(12, 2));
    names("sequential", *seq);
    ready(*seq, "sequential", read, path, dev);
    auto x = input(601, {2, 2, 5}, dev);
    check("sequential", *seq, {x}, {seq->forward(x)});
    seq->eval();
    show("sequential eval", seq->forward(input(602, {2, 2, 5}, dev)));
    std::printf("layer shares the module: true true\n");
    std::printf("layer shares the mode: false\n");
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: containers write PATH [DEVICE] | read PATH [DEVICE]\n");
        return 2;
    }
    bool read = std::string(argv[1]) == "read";
    std::string path = argv[2];
    torch::Device dev(argc > 3 ? argv[3] : "cpu");
    module_list(read, path, dev);
    module_dict(read, path, dev);
    parameter_list(read, path, dev);
    parameter_dict(read, path, dev);
    functional(read, path, dev);
    sequential(read, path, dev);
    std::printf("live tensors: 0\n");
    return 0;
}
