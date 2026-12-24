// nn_ref.cpp -- the native C++ side of nn.iron (#1100, slice 3b): the
// same models built with LibTorch's C++ API in the same order, printed the
// same way.
#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <iostream>
#include <sstream>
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
    torch::Tensor c = t.detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s%s sizes=[%s] grad=%d values=[%s]\n", label.c_str(),
                c10::toString(t.scalar_type()), iron_ref::on(t).c_str(), sizes.c_str(), t.requires_grad() ? 1 : 0,
                vals.c_str());
}

template <typename Dict>
static void show_named(const std::string &label, const Dict &d) {
    for (const auto &p : d) show(label + " " + p.key(), p.value());
}

static void show_value(const std::string &label, double v) {
    show(label, torch::tensor({v}, torch::kDouble));
}

struct NetImpl : torch::nn::Module {
    torch::nn::Linear fc1{nullptr}, fc2{nullptr};
    torch::nn::ReLU act{nullptr};
    torch::nn::Dropout drop{nullptr};
    torch::Tensor scale;

    NetImpl() : torch::nn::Module("Net") {
        auto l1 = torch::nn::Linear(4, 8);
        auto a = torch::nn::ReLU();
        auto d = torch::nn::Dropout(torch::nn::DropoutOptions(0.25));
        auto l2 = torch::nn::Linear(8, 2);
        fc1 = register_module("fc1", l1);
        act = register_module("act", a);
        drop = register_module("drop", d);
        fc2 = register_module("fc2", l2);
        scale = register_buffer("scale", torch::tensor({2.0f}));
    }

    torch::Tensor forward(const torch::Tensor &x) {
        return fc2->forward(drop->forward(act->forward(fc1->forward(x)))).mul(scale);
    }
};
TORCH_MODULE(Net);

static torch::Tensor input(torch::Device dev) {
    return torch::tensor({0.5f, -1.0f, 1.5f, 2.0f, -0.25f, 0.75f, 1.0f, -2.0f}).reshape({2, 4}).to(dev);
}

static void show_net(Net &net, torch::Device dev) {
    std::printf("name %s\n", net->name().c_str());
    show_named("param", net->named_parameters());
    show_named("buffer", net->named_buffers());
    std::string children;
    for (const auto &c : net->named_children()) {
        if (!children.empty()) children += " ";
        children += c.key() + "=" + c.value()->name();
    }
    std::printf("children %s\n", children.c_str());
    net->eval();
    std::printf("training %d %d\n", net->is_training() ? 1 : 0, net->drop->is_training() ? 1 : 0);
    show("forward", net->forward(input(dev)));
}

static void write(const std::string &path, torch::Device dev) {
    torch::manual_seed(0);
    Net net;
    net->to(dev);
    show_net(net, dev);
    std::ostringstream os;
    os << *net;
    std::printf("%s\n", os.str().c_str());

    net->train();
    std::printf("training %d %d\n", net->is_training() ? 1 : 0, net->drop->is_training() ? 1 : 0);
    net->eval();
    torch::nn::MSELoss loss_fn;
    auto target = torch::tensor({1.0f, 0.0f, -1.0f, 0.5f}).reshape({2, 2}).to(dev);
    auto loss = loss_fn->forward(net->forward(input(dev)), target);
    show("loss", loss);
    loss.backward();
    show("fc1.weight.grad", net->fc1->weight.grad());
    // A number, printed from the CPU.
    show_value("total norm", torch::nn::utils::clip_grad_norm_(net->parameters(), 0.5, 2.0));
    show("fc1.weight.grad clipped", net->fc1->weight.grad());
    net->zero_grad();
    std::printf("grad after zero_grad null=%d\n", net->fc1->weight.grad().defined() ? 0 : 1);

    torch::nn::Sequential seq;
    seq->push_back(torch::nn::Linear(4, 3));
    seq->push_back(torch::nn::Tanh());
    seq->push_back(torch::nn::Linear(torch::nn::LinearOptions(3, 1).bias(false)));
    seq->to(dev);
    show_named("seq", seq->named_parameters());
    show("seq forward", seq->forward(input(dev)));

    torch::save(net, path);
}

static void read(const std::string &path, torch::Device dev) {
    torch::manual_seed(1);
    Net net;
    net->to(dev);
    torch::load(net, path);
    show_net(net, dev);
    try {
        torch::load(net, path + ".missing");
    } catch (const std::exception &) {
        std::printf("missing file: error\n");
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: nn_ref write|read PATH [DEVICE]\n");
        return 2;
    }
    torch::Device dev = iron_ref::device(argc, argv, 3);
    if (std::strcmp(argv[1], "write") == 0)
        write(argv[2], dev);
    else
        read(argv[2], dev);
    return 0;
}
