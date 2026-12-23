// write_optimizer.cpp -- writes optimizer_2_15.pt, the checked-in Adam
// state checkpoint_match.iron loads (#2450). Native LibTorch C++, no
// bridge: the file is what torch::save(optimizer, path) of a C++ program
// writes, so it does not name its optimizer as a file Iron saves does. It
// was written with the LibTorch 2.15.0 of the bridge ABI 11 CPU package.
// An Adam with a learning rate of 0.125 over a Linear(3, 2) of known
// parameters, after one step on the sum of squares of its output for an
// input of ones.
//
//   c++ -std=c++20 -I$L/include -I$L/include/torch/csrc/api/include \
//       write_optimizer.cpp -o write_optimizer -L$L/lib -ltorch -ltorch_cpu -lc10 \
//       -Wl,-rpath,$L/lib && ./write_optimizer optimizer_2_15.pt
#include <torch/torch.h>
#include <cstdio>

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: write_optimizer FILE\n");
        return 2;
    }
    torch::nn::Linear linear(3, 2);
    {
        torch::NoGradGuard no_grad;
        linear->weight.copy_(torch::arange(6, torch::kFloat32).reshape({2, 3}).div(10.0));
        linear->bias.copy_(torch::tensor({0.5f, -0.5f}));
    }
    torch::optim::Adam adam(linear->parameters(), torch::optim::AdamOptions(0.125));
    adam.zero_grad();
    linear->forward(torch::ones({2, 3})).square().sum().backward();
    adam.step();
    torch::save(adam, argv[1]);
    return 0;
}
