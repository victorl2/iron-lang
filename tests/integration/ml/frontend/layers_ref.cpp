// layers_ref.cpp -- the native C++ side of layers.iron (#1100, slice 3b):
// the same layers built with LibTorch's C++ API in the same order from the
// same seed, printed the same way.
#include <torch/torch.h>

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
    torch::Tensor c = t.detach().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s sizes=[%s] grad=%d values=[%s]\n", label.c_str(),
                c10::toString(t.scalar_type()), sizes.c_str(), t.requires_grad() ? 1 : 0,
                vals.c_str());
}

template <typename Dict>
static void show_named(const std::string &label, const Dict &d) {
    for (const auto &p : d) show(label + " " + p.key(), p.value());
}

static void show_value(const std::string &label, double v) {
    show(label, torch::tensor({v}, torch::kDouble));
}

static torch::Tensor input() {
    return torch::tensor({0.5f, -1.0f, 1.5f, 2.0f, -0.25f, 0.75f, 1.0f, -2.0f}).reshape({2, 4});
}

int main() {
    torch::manual_seed(0);

    torch::nn::Conv2d conv(torch::nn::Conv2dOptions(1, 2, 3).stride(1).padding(1).dilation(1));
    torch::nn::BatchNorm2d bn(2);
    torch::nn::MaxPool2d pool(torch::nn::MaxPool2dOptions(2));
    auto img = torch::tensor({1.0f, 2.0f, 0.0f, -1.0f, 0.5f, 1.5f, -2.0f, 3.0f, 1.0f, 0.0f, 2.5f, -0.5f,
                              0.25f, 1.0f, -1.5f, 2.0f})
                   .reshape({1, 1, 4, 4});
    auto c = conv->forward(img);
    show("conv", c);
    auto b = bn->forward(c);
    show("bn", b);
    show_named("bn buffer", bn->named_buffers());
    show("pool", pool->forward(b));

    torch::nn::LSTM lstm(4, 3);
    auto seqin = input().reshape({2, 1, 4});
    auto lo = lstm->forward(seqin);
    show("lstm output", std::get<0>(lo));
    show("lstm h", std::get<0>(std::get<1>(lo)));
    show("lstm c", std::get<1>(std::get<1>(lo)));
    torch::nn::GRU gru(torch::nn::GRUOptions(4, 2).num_layers(2).bidirectional(true));
    auto go = gru->forward(seqin);
    show("gru output", std::get<0>(go));
    show("gru h", std::get<1>(go));

    auto logits = torch::tensor({1.0f, 2.0f, 0.5f, -1.0f, 0.0f, 3.0f}).reshape({2, 3});
    auto labels = torch::tensor({1, 2}, torch::kLong);
    torch::nn::CrossEntropyLoss ce(
        torch::nn::CrossEntropyLossOptions().reduction(torch::kSum).label_smoothing(0.1));
    show("cross entropy", ce->forward(logits, labels));
    show("log softmax", torch::nn::LogSoftmax(1)->forward(logits));
    show("gelu tanh", torch::nn::GELU(torch::nn::GELUOptions().approximate("tanh"))->forward(logits));
    show("layer norm", torch::nn::LayerNorm(torch::nn::LayerNormOptions({3}))->forward(logits));
    torch::nn::Embedding emb(torch::nn::EmbeddingOptions(5, 2).padding_idx(0));
    show("embedding", emb->forward(torch::tensor({0, 3, 4}, torch::kLong)));
    show("flatten", torch::nn::Flatten()->forward(img));

    auto w = torch::zeros({2, 3});
    show("xavier_uniform", torch::nn::init::xavier_uniform_(w, 1.0));
    show("kaiming_normal", torch::nn::init::kaiming_normal_(w, 0.0, torch::kFanOut, torch::kReLU));
    show("constant", torch::nn::init::constant_(w, 0.5));
    show_value("gain", torch::nn::init::calculate_gain(torch::kLeakyReLU, 0.2));

    try {
        torch::nn::Conv2d bad(torch::nn::Conv2dOptions(1, 2, torch::ExpandingArray<2>({3, 3, 3})));
        std::printf("bad conv: no error\n");
    } catch (const std::exception &) {
        std::printf("bad conv: error\n");
    }
    return 0;
}
