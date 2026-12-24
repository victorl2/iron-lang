// jit_ref.cpp -- the native C++ side of jit.iron (#2815): the TorchScript
// model loaded with torch::jit::load and run through LibTorch's C++ API,
// printed the same way.
//
//   jit_ref write PATH [DEVICE] | read PATH [DEVICE]
#include <torch/script.h>
#include <torch/torch.h>

#include "ref_cuda.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    torch::Tensor c = t.detach().to(torch::kCPU).to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s%s sizes=[%s] values=[%s]\n", label.c_str(), c10::toString(t.scalar_type()),
                iron_ref::on(t).c_str(), sizes.c_str(), vals.c_str());
}

static torch::Tensor input(const torch::Device &device) {
    std::vector<double> vs;
    for (int i = 0; i < 60; i++) vs.push_back(static_cast<double>((i * 37) % 17 - 8) / 8.0);
    return torch::tensor(vs, torch::kDouble).reshape({3, 5, 4}).to(device, torch::kFloat);
}

static void run(torch::jit::Module &m, const torch::Device &device) {
    std::printf("type %s\n", m.type()->name()->qualifiedName().c_str());
    for (const auto &p : m.named_parameters()) show("parameter " + p.name, p.value);
    torch::Tensor x = input(device);
    m.eval();
    show("forward eval", m.forward({x}).toTensor());

    m.train();
    torch::Tensor xg = x.clone().requires_grad_();
    torch::Tensor out = m.forward({xg}).toTensor();
    show("forward train", out);
    out.mul(out).sum().backward();
    for (const auto &p : m.named_parameters()) {
        if (!p.value.grad().defined())
            std::printf("grad %s: none\n", p.name.c_str());
        else
            show("grad " + p.name, p.value.grad());
    }
    if (xg.grad().defined()) show("grad input", xg.grad());

    m.eval();
    // MlScriptModule.freeze freezes a deep copy: upstream freeze changes the
    // attribute lists of the module it is given (iron_ml_jit.cpp).
    torch::jit::Module frozen = torch::jit::freeze(m.deepcopy());
    show("frozen forward", frozen.forward({x}).toTensor());
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: jit_ref write|read PATH [DEVICE]\n");
        return 2;
    }
    torch::Device device = iron_ref::device(argc, argv, 3);
    torch::set_num_threads(1);
    if (std::string(argv[1]) == "write") {
        const char *dir = std::getenv("IRON_ML_FIXTURES");
        torch::jit::Module m = torch::jit::load(std::string(dir ? dir : "") + "/jit_lstm_2_15.pt", device);
        run(m, device);
        m.save(argv[2]);
    } else {
        torch::jit::Module m = torch::jit::load(argv[2], device);
        run(m, device);
    }
    return 0;
}
