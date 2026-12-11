// write_archive.cpp -- writes archive_2_15.pt, the checked-in archive
// archive_fixture.iron reads (#1449). Native LibTorch C++, no bridge: the
// file is what a C++ program, or an Iron program of an older bridge ABI,
// wrote. It was written with the LibTorch 2.15.0 of the bridge ABI 4 CPU
// package. Every value is computed, not drawn, so the reader checks them
// exactly.
//
//   c++ -std=c++20 -I$L/include -I$L/include/torch/csrc/api/include \
//       write_archive.cpp -o write_archive -L$L/lib -ltorch -ltorch_cpu -lc10 \
//       -Wl,-rpath,$L/lib && ./write_archive archive_2_15.pt
#include <torch/torch.h>
#include <cstdio>

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: write_archive FILE\n");
        return 2;
    }
    torch::NoGradGuard no_grad;
    torch::serialize::OutputArchive archive;
    auto f32 = torch::arange(6, torch::kFloat32).reshape({2, 3}).mul(0.5).sub(1.0);
    archive.write("f32", f32);
    archive.write("f64", torch::arange(4, torch::kFloat64).div(3.0));
    archive.write("i64", torch::arange(5, torch::kInt64).mul(-7));
    archive.write("bool", torch::tensor({true, false, true}));
    archive.write("bf16", torch::arange(3, torch::kFloat32).add(0.25).to(torch::kBFloat16));
    // A strided tensor: saved with its own storage.
    archive.write("transposed", f32.t());
    archive.write("step", c10::IValue(int64_t{42}));
    archive.write("lr", c10::IValue(0.125));
    archive.write("nesterov", c10::IValue(true));
    archive.write("name", c10::IValue(std::string("iron fixture")));

    // A Linear(3, 2) with known parameters, as Module::save writes it.
    torch::nn::Linear linear(3, 2);
    linear->weight.copy_(torch::arange(6, torch::kFloat32).reshape({2, 3}).div(10.0));
    linear->bias.copy_(torch::tensor({0.5f, -0.5f}));
    torch::serialize::OutputArchive model;
    linear->save(model);
    archive.write("model", model);
    archive.save_to(argv[1]);
    std::printf("wrote %s\n", argv[1]);
    return 0;
}
