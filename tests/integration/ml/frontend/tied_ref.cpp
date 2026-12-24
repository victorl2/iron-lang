// tied_ref.cpp -- the native C++ side of tied.iron (#2839): a model with a
// tied weight and a submodule registered under two parents, trained,
// saved, loaded and trained on through LibTorch's C++ API, printed the
// same way.
//
// LibTorch's Module::named_parameters() lists a tensor registered under
// two names under each of them (here head.weight is embed.weight, and
// decoder.norm.gain is encoder.norm.gain), and its optimizers take a list
// as it is, so an optimizer made from parameters() would step those
// tensors twice a step and update their state twice. PyTorch lists each
// tensor once, and so does the ml module's parameters() (a deliberate
// difference from LibTorch, docs/ml.md). This reference therefore removes
// the duplicates itself, keeping the first name of each tensor: the
// numbers it prints are those of the model PyTorch trains
// (tied_pytorch.py), not those of LibTorch's own list.
#include <torch/torch.h>

#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <utility>
#include <vector>

static torch::Device device = torch::kCPU;

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

static void show(const std::string &label, const torch::Tensor &t) {
    std::string vals;
    torch::Tensor c = t.detach().to(torch::kCPU).to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: [%s]%s\n", label.c_str(), vals.c_str(), iron_ref::on(t).c_str());
}

// The parameters of m, each tensor once under its first name: see above.
static std::vector<std::pair<std::string, torch::Tensor>> unique_named(
    const torch::OrderedDict<std::string, torch::Tensor> &all) {
    std::vector<std::pair<std::string, torch::Tensor>> out;
    std::set<const c10::TensorImpl *> seen;
    for (const auto &item : all)
        if (seen.insert(item.value().unsafeGetTensorImpl()).second) out.emplace_back(item.key(), item.value());
    return out;
}

static std::vector<torch::Tensor> unique_parameters(torch::nn::Module &m) {
    std::vector<torch::Tensor> out;
    for (auto &p : unique_named(m.named_parameters())) out.push_back(p.second);
    return out;
}

static void show_params(const std::string &label, torch::nn::Module &m) {
    for (auto &p : unique_named(m.named_parameters())) show(label + " " + p.first, p.second);
}

static std::string names(const std::vector<std::pair<std::string, torch::Tensor>> &items) {
    std::string out;
    for (const auto &p : items) {
        if (!out.empty()) out += " ";
        out += p.first;
    }
    return out;
}

static torch::Tensor f32(std::vector<float> values, std::vector<int64_t> sizes) {
    return torch::tensor(values).reshape(sizes).to(device);
}

static std::shared_ptr<torch::nn::Module> model(bool other) {
    std::vector<float> w = {0.5f,   -0.25f, 0.75f, 0.125f,  -0.5f, 0.25f, 0.375f,  -0.75f, 0.625f, 0.125f,
                            -0.375f, 0.5f,  -0.125f, 0.875f, 0.25f, -0.625f, 0.25f, -0.5f, -0.125f, 0.375f};
    std::vector<float> gain = {1.0f, 0.75f, 1.25f, 0.5f};
    std::vector<float> offset = {0.125f, -0.25f, 0.0f, 0.25f};
    std::vector<float> bias = {0.25f, -0.125f, 0.0f, 0.375f, -0.25f};
    std::vector<float> table = {0.0f, 0.5f, -0.5f, 0.25f, 0.0f};
    if (other) {
        for (size_t i = 0; i < w.size(); i++) w[i] = 0.0625f * static_cast<float>(i);
        gain = {2.0f, 2.0f, 2.0f, 2.0f};
        offset = {1.0f, 1.0f, 1.0f, 1.0f};
        bias = {3.0f, 3.0f, 3.0f, 3.0f, 3.0f};
        table = {4.0f, 4.0f, 4.0f, 4.0f, 4.0f};
    }
    auto m = std::make_shared<torch::nn::Module>("Tied");
    auto t = m->register_buffer("table", f32(table, {5}));
    auto embed = std::make_shared<torch::nn::Module>("Embed");
    auto weight = embed->register_parameter("weight", f32(w, {5, 4}));
    m->register_module("embed", embed);
    auto norm = std::make_shared<torch::nn::Module>("Norm");
    norm->register_parameter("gain", f32(gain, {4}));
    norm->register_buffer("offset", f32(offset, {4}));
    auto encoder = std::make_shared<torch::nn::Module>("Encoder");
    encoder->register_module("norm", norm);
    m->register_module("encoder", encoder);
    auto decoder = std::make_shared<torch::nn::Module>("Decoder");
    decoder->register_module("norm", norm);
    m->register_module("decoder", decoder);
    auto head = std::make_shared<torch::nn::Module>("Head");
    head->register_parameter("weight", weight);
    head->register_parameter("bias", f32(bias, {5}));
    head->register_buffer("table", t);
    m->register_module("head", head);
    return m;
}

static torch::Tensor loss_of(torch::nn::Module &m) {
    auto ps = m.named_parameters();
    auto bs = m.named_buffers();
    auto idx = torch::tensor({0, 3, 1, 4, 2, 3}, torch::kLong).to(device);
    auto target = torch::tensor({1, 2, 4, 0, 3, 1}, torch::kLong).to(device);
    auto e = torch::embedding(ps["embed.weight"], idx);
    auto h1 = torch::tanh(e * ps["encoder.norm.gain"] + bs["encoder.norm.offset"]);
    auto h2 = h1 * ps["decoder.norm.gain"] + bs["decoder.norm.offset"];
    auto logits = torch::matmul(h2, ps["head.weight"].t()) + ps["head.bias"] + bs["table"];
    return torch::nn::functional::cross_entropy(logits, target);
}

static void step(torch::nn::Module &m, torch::optim::Optimizer &opt, const std::string &label) {
    opt.zero_grad();
    auto loss = loss_of(m);
    loss.backward();
    opt.step();
    show(label + " loss", loss);
}

// Adam with beta1 = 0: see tied_pytorch.py.
static torch::optim::AdamOptions adam_options() {
    return torch::optim::AdamOptions(0.1).betas({0.0, 0.75}).eps(1e-8).weight_decay(0.0);
}

static void write(const std::string &path) {
    auto m = model(false);
    std::printf("parameters: %s\n", names(unique_named(m->named_parameters())).c_str());
    std::printf("buffers: %s\n", names(unique_named(m->named_buffers())).c_str());
    torch::optim::Adam opt(unique_parameters(*m), adam_options());
    for (int i = 0; i < 3; i++) step(*m, opt, "adam " + std::to_string(i));
    show_params("adam", *m);
    {
        torch::serialize::OutputArchive a;
        m->save(a);
        a.save_to(path);
    }
    torch::save(opt, path + ".opt");
    step(*m, opt, "next step");
    show_params("next step", *m);

    auto m2 = model(false);
    torch::optim::SGD sgd(unique_parameters(*m2), torch::optim::SGDOptions(0.125).momentum(0.5));
    for (int i = 0; i < 3; i++) step(*m2, sgd, "sgd " + std::to_string(i));
    show_params("sgd", *m2);
}

static void read(const std::string &path) {
    auto m = model(true);
    {
        torch::serialize::InputArchive a;
        a.load_from(path, device);
        m->load(a);
    }
    show_params("loaded", *m);
    show("loaded head.weight", m->named_parameters()["head.weight"]);
    show("loaded decoder.norm.gain", m->named_parameters()["decoder.norm.gain"]);
    show("loaded table", m->named_buffers()["table"]);
    show("loaded head.table", m->named_buffers()["head.table"]);
    torch::optim::Adam opt(unique_parameters(*m), adam_options());
    torch::load(opt, path + ".opt", device);
    step(*m, opt, "next step");
    show_params("next step", *m);
}

int main(int argc, char **argv) {
    if (argc != 3 && argc != 4) {
        std::printf("usage: tied_ref write|read PATH [DEVICE]\n");
        return 2;
    }
    device = iron_ref::device(argc, argv, 3);
    torch::set_num_threads(1);
    if (std::string(argv[1]) == "write")
        write(argv[2]);
    else
        read(argv[2]);
    return 0;
}
