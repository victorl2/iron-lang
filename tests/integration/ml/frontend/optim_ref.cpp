// optim_ref.cpp -- the native C++ side of optim.iron (#1100, slice 3c): the
// same training, checkpoints, schedulers and LBFGS through LibTorch's C++
// API, printed the same way. The device is the third argument, as there.
#include "ref_cuda.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

static std::string line(const std::string &label, const torch::Tensor &t) {
    std::string sizes;
    for (size_t i = 0; i < t.sizes().size(); i++) {
        if (i) sizes += ",";
        sizes += std::to_string(t.sizes()[i]);
    }
    std::string vals;
    // Read on the CPU: the values of a device tensor are copied back first.
    torch::Tensor c = t.detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    return label + ": dtype=" + c10::toString(t.scalar_type()) + iron_ref::on(t) + " sizes=[" + sizes +
           "] values=[" + vals + "]";
}

static void show(const std::string &label, const torch::Tensor &t) {
    std::printf("%s\n", line(label, t).c_str());
}

// Adam's state in the optimizer file at path, with the device each tensor
// was loaded on (the archive is read as it was saved, nothing is moved),
// sorted as optim.iron sorts it.
static void show_adam_state(const std::string &label, const std::string &path) {
    torch::serialize::InputArchive a;
    a.load_from(path);
    torch::serialize::InputArchive state;
    a.read("state", state);
    std::vector<std::string> lines;
    for (const auto &k : state.keys()) {
        torch::serialize::InputArchive s;
        state.read(k, s);
        c10::IValue step;
        s.read("step", step);
        lines.push_back(label + " step: " + std::to_string(step.toInt()));
        for (const char *name : {"exp_avg", "exp_avg_sq"}) {
            torch::Tensor t;
            s.read(name, t, true);
            lines.push_back(line(label + " " + name, t));
        }
    }
    std::sort(lines.begin(), lines.end());
    for (const auto &l : lines) std::printf("%s\n", l.c_str());
}

static void show_value(const std::string &label, double v) {
    std::printf("%s: %llu\n", label.c_str(), static_cast<unsigned long long>(bits(v)));
}

template <typename M>
static void show_params(const std::string &label, M &m) {
    for (const auto &p : m->named_parameters()) show(label + " " + p.key(), p.value());
}

static torch::nn::Sequential model(const torch::Device &dev) {
    // One statement per layer: the order of a call's arguments is
    // unspecified, and each layer draws its initial weights. They are
    // drawn on the CPU and the model is then moved.
    torch::nn::Sequential seq;
    seq->push_back(torch::nn::Linear(3, 4));
    seq->push_back(torch::nn::Tanh());
    seq->push_back(torch::nn::Linear(4, 1));
    seq->to(dev);
    return seq;
}

static torch::Tensor data_x(const torch::Device &dev) {
    return torch::tensor({0.5f, -1.0f, 2.0f, 1.5f, 0.25f, -0.5f, -2.0f, 1.0f, 0.0f, 0.75f, -1.5f,
                          1.25f, -0.25f, 2.5f, 0.5f, 1.0f, 1.0f, -1.0f})
        .reshape({6, 3})
        .to(dev);
}

static torch::Tensor data_y(const torch::Device &dev) {
    return torch::tensor({1.0f, -0.5f, 0.25f, 2.0f, -1.0f, 0.5f}).reshape({6, 1}).to(dev);
}

static torch::Tensor train_step(torch::nn::Sequential &net, torch::optim::Optimizer &opt,
                                torch::nn::MSELoss &loss_fn, const torch::Device &dev) {
    opt.zero_grad();
    auto loss = loss_fn->forward(net->forward(data_x(dev)), data_y(dev));
    loss.backward();
    opt.step();
    return loss;
}

static void write(const std::string &path, const torch::Device &dev) {
    torch::manual_seed(0);
    auto net = model(dev);
    torch::nn::MSELoss loss_fn;
    torch::optim::Adam opt(net->parameters(), torch::optim::AdamOptions());
    for (int i = 0; i < 5; i++) show("adam loss " + std::to_string(i), train_step(net, opt, loss_fn, dev));
    show_params("trained", net);
    torch::save(net, path);
    torch::save(opt, path + ".opt");
    show_adam_state("saved state", path + ".opt");
    show("next step loss", train_step(net, opt, loss_fn, dev));
    show_params("next step", net);
    show("prediction", net->forward(data_x(dev)));

    torch::manual_seed(1);
    torch::nn::Linear a(3, 2);
    a->to(dev);
    torch::nn::Linear b(2, 1);
    b->to(dev);
    torch::optim::SGD sgd(a->parameters(),
                          torch::optim::SGDOptions(0.1).momentum(0.9).weight_decay(0.01).nesterov(true));
    sgd.add_param_group(torch::optim::OptimizerParamGroup(
        b->parameters(), std::make_unique<torch::optim::SGDOptions>(0.5)));
    std::printf("groups %zu\n", sgd.param_groups().size());
    for (int k = 0; k < 2; k++) {
        sgd.zero_grad();
        auto l = loss_fn->forward(b->forward(a->forward(data_x(dev))), data_y(dev));
        l.backward();
        sgd.step();
    }
    show_params("sgd a", a);
    show_params("sgd b", b);

    torch::optim::StepLR sched(sgd, 2, 0.5);
    for (int s = 0; s < 5; s++) {
        sched.step();
        show_value("step_lr " + std::to_string(s) + " lr0", sgd.param_groups()[0].options().get_lr());
        show_value("step_lr " + std::to_string(s) + " lr1", sgd.param_groups()[1].options().get_lr());
    }

    torch::optim::RMSprop other(a->parameters(), torch::optim::RMSpropOptions());
    torch::optim::ReduceLROnPlateauScheduler plateau(
        other, torch::optim::ReduceLROnPlateauScheduler::min, 0.5f, 1);
    for (double metric : {1.0, 0.5, 0.6, 0.7, 0.8}) {
        plateau.step(static_cast<float>(metric));
        show_value("plateau lr", other.param_groups()[0].options().get_lr());
    }

    torch::nn::Linear c(3, 1);
    c->to(dev);
    torch::optim::Adagrad ada(c->parameters(), torch::optim::AdagradOptions());
    torch::optim::AdamW adw(c->parameters(), torch::optim::AdamWOptions());
    auto lc = loss_fn->forward(c->forward(data_x(dev)), data_y(dev));
    lc.backward();
    ada.step();
    adw.step();
    show_params("adagrad adamw", c);

    // Two groups given to the constructor: LibTorch's add_param_group makes
    // no state for the second one of an Adagrad (#2838).
    torch::nn::Linear g(3, 2);
    g->to(dev);
    torch::nn::Linear h(2, 1);
    h->to(dev);
    std::vector<torch::optim::OptimizerParamGroup> two;
    two.emplace_back(g->parameters());
    two.emplace_back(h->parameters(), std::make_unique<torch::optim::AdagradOptions>(0.5));
    torch::optim::Adagrad grouped(two, torch::optim::AdagradOptions(0.1));
    for (int k = 0; k < 3; k++) {
        grouped.zero_grad();
        auto lg = loss_fn->forward(h->forward(g->forward(data_x(dev))), data_y(dev));
        lg.backward();
        grouped.step();
    }
    show_params("adagrad group 0", g);
    show_params("adagrad group 1", h);

    auto w = torch::zeros({2}, torch::kDouble).to(dev).requires_grad_();
    auto t = torch::tensor({3.0, -1.0}, torch::kDouble).to(dev);
    torch::optim::LBFGS lbfgs({w}, torch::optim::LBFGSOptions());
    auto first = lbfgs.step([&] {
        lbfgs.zero_grad();
        auto d = w - t;
        auto q = (d * d).sum();
        q.backward();
        return q;
    });
    show_value("lbfgs first loss", first.item<double>());
    show("lbfgs w", w);

    try {
        lbfgs.step([&] { return w.reshape({5}); });
        std::printf("closure error: none\n");
    } catch (const std::exception &) {
        std::printf("closure error: Tensor.reshape\n");
    }
    // MlOptimizer.step refuses LBFGS before LibTorch: upstream's LBFGS
    // calls the closure it is not given.
    std::printf("lbfgs step without closure: error\n");
}

static void read(const std::string &path, const torch::Device &dev) {
    torch::manual_seed(7);
    auto net = model(dev);
    torch::nn::MSELoss loss_fn;
    torch::load(net, path);
    show_params("trained", net);
    torch::optim::Adam opt(net->parameters(), torch::optim::AdamOptions());
    show_adam_state("saved state", path + ".opt");
    torch::load(opt, path + ".opt");
    // What the loaded optimizer holds, through the file it writes.
    torch::save(opt, path + ".opt.loaded");
    show_adam_state("loaded state", path + ".opt.loaded");
    show("next step loss", train_step(net, opt, loss_fn, dev));
    show_params("next step", net);
    net->eval();
    show("prediction", net->forward(data_x(dev)));
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) {
        std::printf("usage: optim_ref write|read PATH [DEVICE]\n");
        return 2;
    }
    torch::Device dev = iron_ref::device(argc, argv, 3);
    if (std::strcmp(argv[1], "write") == 0)
        write(argv[2], dev);
    else
        read(argv[2], dev);
    return 0;
}
