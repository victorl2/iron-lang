// layers_ref.cpp -- the native C++ side of layers.iron (#1100, slice 3b):
// the same layers built with LibTorch's C++ API in the same order from the
// same seed, printed the same way.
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

static torch::Tensor input(torch::Device dev) {
    return torch::tensor({0.5f, -1.0f, 1.5f, 2.0f, -0.25f, 0.75f, 1.0f, -2.0f}).reshape({2, 4}).to(dev);
}

// layers_ref [DEVICE]: cpu without one. Every layer is made on the CPU and
// moved, every input is moved, as layers.iron does.
int main(int argc, char **argv) {
    torch::Device dev = iron_ref::device(argc, argv, 1);
    torch::manual_seed(0);

    torch::nn::Conv2d conv(torch::nn::Conv2dOptions(1, 2, 3).stride(1).padding(1).dilation(1));
    torch::nn::BatchNorm2d bn(2);
    torch::nn::MaxPool2d pool(torch::nn::MaxPool2dOptions(2));
    conv->to(dev);
    bn->to(dev);
    pool->to(dev);
    auto img = torch::tensor({1.0f, 2.0f, 0.0f, -1.0f, 0.5f, 1.5f, -2.0f, 3.0f, 1.0f, 0.0f, 2.5f, -0.5f,
                              0.25f, 1.0f, -1.5f, 2.0f})
                   .reshape({1, 1, 4, 4})
                   .to(dev);
    auto c = conv->forward(img);
    show("conv", c);
    auto b = bn->forward(c);
    show("bn", b);
    show_named("bn buffer", bn->named_buffers());
    show("pool", pool->forward(b));

    torch::nn::LSTM lstm(4, 3);
    lstm->to(dev);
    auto seqin = input(dev).reshape({2, 1, 4});
    auto lo = lstm->forward(seqin);
    show("lstm output", std::get<0>(lo));
    show("lstm h", std::get<0>(std::get<1>(lo)));
    show("lstm c", std::get<1>(std::get<1>(lo)));
    torch::nn::GRU gru(torch::nn::GRUOptions(4, 2).num_layers(2).bidirectional(true));
    gru->to(dev);
    auto go = gru->forward(seqin);
    show("gru output", std::get<0>(go));
    show("gru h", std::get<1>(go));

    auto logits = torch::tensor({1.0f, 2.0f, 0.5f, -1.0f, 0.0f, 3.0f}).reshape({2, 3}).to(dev);
    auto labels = torch::tensor({1, 2}, torch::kLong).to(dev);
    torch::nn::CrossEntropyLoss ce(
        torch::nn::CrossEntropyLossOptions().reduction(torch::kSum).label_smoothing(0.1));
    ce->to(dev);
    show("cross entropy", ce->forward(logits, labels));
    torch::nn::LogSoftmax log_softmax(1);
    log_softmax->to(dev);
    show("log softmax", log_softmax->forward(logits));
    torch::nn::GELU gelu(torch::nn::GELUOptions().approximate("tanh"));
    gelu->to(dev);
    show("gelu tanh", gelu->forward(logits));
    torch::nn::LayerNorm layer_norm(torch::nn::LayerNormOptions({3}));
    layer_norm->to(dev);
    show("layer norm", layer_norm->forward(logits));
    torch::nn::Embedding emb(torch::nn::EmbeddingOptions(5, 2).padding_idx(0));
    emb->to(dev);
    show("embedding", emb->forward(torch::tensor({0, 3, 4}, torch::kLong).to(dev)));
    torch::nn::Flatten flatten;
    flatten->to(dev);
    show("flatten", flatten->forward(img));

    // On the device: the two random initializations draw from its
    // generator, seeded at the top and untouched since.
    auto w = torch::zeros({2, 3}).to(dev);
    show("xavier_uniform", torch::nn::init::xavier_uniform_(w, 1.0));
    show("kaiming_normal", torch::nn::init::kaiming_normal_(w, 0.0, torch::kFanOut, torch::kReLU));
    show("constant", torch::nn::init::constant_(w, 0.5));
    // A number, printed from the CPU.
    show_value("gain", torch::nn::init::calculate_gain(torch::kLeakyReLU, 0.2));

    try {
        torch::nn::Conv2d bad(torch::nn::Conv2dOptions(1, 2, torch::ExpandingArray<2>({3, 3, 3})));
        std::printf("bad conv: no error\n");
    } catch (const std::exception &) {
        std::printf("bad conv: error\n");
    }
    return 0;
}
