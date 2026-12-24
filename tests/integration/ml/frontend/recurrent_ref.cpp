// recurrent_ref.cpp -- the native C++ side of recurrent.iron (#2813): the same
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

static void case_rnn(bool read, const std::string &path, torch::Device dev) {
    made(read, 100);
    nn::RNN m(4, 3);
    ready(*m, "rnn", read, path, dev);
    auto a = input(110, {5, 2, 4}, dev);
    torch::manual_seed(119);
    auto r = m->forward(a);
    check("rnn", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(120, {5, 2, 4}, dev);
    torch::manual_seed(129);
    auto r2 = m->forward(a2);
    show("rnn eval out0", std::get<0>(r2));
    show("rnn eval out1", std::get<1>(r2));
}

static void case_rnn_relu(bool read, const std::string &path, torch::Device dev) {
    made(read, 200);
    nn::RNN m(nn::RNNOptions(4, 3).num_layers(2).nonlinearity(torch::kReLU).batch_first(true).dropout(0.25).bidirectional(true));
    ready(*m, "rnn_relu", read, path, dev);
    auto a = input(210, {2, 5, 4}, dev);
    auto b = input(211, {4, 2, 3}, dev);
    torch::manual_seed(219);
    auto r = m->forward(a, b);
    check("rnn relu", *m, {a, b}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(220, {2, 5, 4}, dev);
    auto b2 = input(221, {4, 2, 3}, dev);
    torch::manual_seed(229);
    auto r2 = m->forward(a2, b2);
    show("rnn relu eval out0", std::get<0>(r2));
    show("rnn relu eval out1", std::get<1>(r2));
}

static void case_rnn_no_bias(bool read, const std::string &path, torch::Device dev) {
    made(read, 300);
    nn::RNN m(nn::RNNOptions(4, 3).bias(false));
    ready(*m, "rnn_no_bias", read, path, dev);
    auto a = input(310, {5, 2, 4}, dev);
    torch::manual_seed(319);
    auto r = m->forward(a);
    check("rnn no bias", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(320, {5, 2, 4}, dev);
    torch::manual_seed(329);
    auto r2 = m->forward(a2);
    show("rnn no bias eval out0", std::get<0>(r2));
    show("rnn no bias eval out1", std::get<1>(r2));
}

static void case_rnn_cell(bool read, const std::string &path, torch::Device dev) {
    made(read, 400);
    nn::RNNCell m(4, 3);
    ready(*m, "rnn_cell", read, path, dev);
    auto a = input(410, {2, 4}, dev);
    torch::manual_seed(419);
    check("rnn cell", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(420, {2, 4}, dev);
    torch::manual_seed(429);
    show("rnn cell eval out0", m->forward(a2));
}

static void case_rnn_cell_relu(bool read, const std::string &path, torch::Device dev) {
    made(read, 500);
    nn::RNNCell m(nn::RNNCellOptions(4, 3).bias(false).nonlinearity(torch::kReLU));
    ready(*m, "rnn_cell_relu", read, path, dev);
    auto a = input(510, {2, 4}, dev);
    auto b = input(511, {2, 3}, dev);
    torch::manual_seed(519);
    check("rnn cell relu", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(520, {2, 4}, dev);
    auto b2 = input(521, {2, 3}, dev);
    torch::manual_seed(529);
    show("rnn cell relu eval out0", m->forward(a2, b2));
}

static void case_lstm_cell(bool read, const std::string &path, torch::Device dev) {
    made(read, 600);
    nn::LSTMCell m(4, 3);
    ready(*m, "lstm_cell", read, path, dev);
    auto a = input(610, {2, 4}, dev);
    torch::manual_seed(619);
    auto r = m->forward(a);
    check("lstm cell", *m, {a}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(620, {2, 4}, dev);
    torch::manual_seed(629);
    auto r2 = m->forward(a2);
    show("lstm cell eval out0", std::get<0>(r2));
    show("lstm cell eval out1", std::get<1>(r2));
}

static void case_lstm_cell_from(bool read, const std::string &path, torch::Device dev) {
    made(read, 700);
    nn::LSTMCell m(nn::LSTMCellOptions(4, 3).bias(false));
    ready(*m, "lstm_cell_from", read, path, dev);
    auto a = input(710, {2, 4}, dev);
    auto b = input(711, {2, 3}, dev);
    auto c = input(712, {2, 3}, dev);
    torch::manual_seed(719);
    auto r = m->forward(a, std::make_tuple(b, c));
    check("lstm cell from", *m, {a, b, c}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(720, {2, 4}, dev);
    auto b2 = input(721, {2, 3}, dev);
    auto c2 = input(722, {2, 3}, dev);
    torch::manual_seed(729);
    auto r2 = m->forward(a2, std::make_tuple(b2, c2));
    show("lstm cell from eval out0", std::get<0>(r2));
    show("lstm cell from eval out1", std::get<1>(r2));
}

static void case_gru_cell(bool read, const std::string &path, torch::Device dev) {
    made(read, 800);
    nn::GRUCell m(4, 3);
    ready(*m, "gru_cell", read, path, dev);
    auto a = input(810, {2, 4}, dev);
    torch::manual_seed(819);
    check("gru cell", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(820, {2, 4}, dev);
    torch::manual_seed(829);
    show("gru cell eval out0", m->forward(a2));
}

static void case_gru_cell_from(bool read, const std::string &path, torch::Device dev) {
    made(read, 900);
    nn::GRUCell m(nn::GRUCellOptions(4, 3).bias(false));
    ready(*m, "gru_cell_from", read, path, dev);
    auto a = input(910, {2, 4}, dev);
    auto b = input(911, {2, 3}, dev);
    torch::manual_seed(919);
    check("gru cell from", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(920, {2, 4}, dev);
    auto b2 = input(921, {2, 3}, dev);
    torch::manual_seed(929);
    show("gru cell from eval out0", m->forward(a2, b2));
}

static void unrolled(bool read, const std::string &path, torch::Device dev) {
    made(read, 5000);
    nn::LSTMCell cell(3, 2);
    ready(*cell, "unrolled", read, path, dev);
    auto xs = input(5001, {4, 2, 3}, dev);
    auto h = plain(5002, {2, 2}, dev);
    auto c = plain(5003, {2, 2}, dev);
    for (int t = 0; t < 4; t++) {
        auto step = cell->forward(xs.select(0, t), std::make_tuple(h, c));
        h = std::get<0>(step);
        c = std::get<1>(step);
    }
    check("unrolled", *cell, {xs}, {h, c});
    try {
        cell->forward(input(5004, {2, 5}, dev));
        std::printf("wrong input size: ok\n");
    } catch (const std::exception &) {
        std::printf("wrong input size: error\n");
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: recurrent write PATH [DEVICE] | read PATH [DEVICE]\n");
        return 2;
    }
    bool read = std::string(argv[1]) == "read";
    std::string path = argv[2];
    torch::Device dev(argc > 3 ? argv[3] : "cpu");
    case_rnn(read, path, dev);
    case_rnn_relu(read, path, dev);
    case_rnn_no_bias(read, path, dev);
    case_rnn_cell(read, path, dev);
    case_rnn_cell_relu(read, path, dev);
    case_lstm_cell(read, path, dev);
    case_lstm_cell_from(read, path, dev);
    case_gru_cell(read, path, dev);
    case_gru_cell_from(read, path, dev);
    unrolled(read, path, dev);
    std::printf("live tensors: 0\n");
    return 0;
}
