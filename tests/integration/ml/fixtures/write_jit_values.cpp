// write_jit_values.cpp -- writes jit_values_2_15.pt, a TorchScript module of
// what the modules make_jit_fixtures.py scripts do not have (#2815): a
// weight two submodules share, an integer buffer, a buffer and a parameter
// kept in an attribute list too, and methods that return a list that
// contains itself, a very deep one and a string with a zero byte in it.
// The second file, jit_state_2_15.pt, is a module whose submodule saves and
// restores its own state (__getstate__, __setstate__), as quantized and
// packed layers do. jit.iron reads both. Native LibTorch C++, no bridge; written with the
// LibTorch 2.15.0 CPU package. Every value is computed, not drawn.
//
//   c++ -std=c++20 -I$L/include -I$L/include/torch/csrc/api/include \
//       write_jit_values.cpp -o write_jit_values -L$L/lib -ltorch -ltorch_cpu -lc10 \
//       -Wl,-rpath,$L/lib && ./write_jit_values jit_values_2_15.pt jit_state_2_15.pt
#include <torch/script.h>

#include <cstdio>

int main(int argc, char **argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: write_jit_values VALUES STATE\n");
        return 2;
    }
    auto leaf = [](at::Tensor t) { return t.requires_grad_(true); };
    at::Tensor tied = leaf(torch::arange(4, torch::kFloat32).reshape({2, 2}).mul(0.5).sub(0.5));

    auto unit = std::make_shared<torch::jit::CompilationUnit>();
    torch::jit::Module first("__torch__.First", unit);
    first.register_parameter("weight", tied, false);
    first.define("def forward(self, x):\n    return torch.mm(x, self.weight)\n");
    torch::jit::Module second("__torch__.Second", unit);
    second.register_parameter("weight", tied, false);
    second.define("def forward(self, x):\n    return torch.mm(x, self.weight.t())\n");

    torch::jit::Module m("__torch__.Values", unit);
    m.register_module("first", first);
    m.register_module("second", second);
    at::Tensor bias = leaf(torch::tensor({0.25f, -0.5f}));
    m.register_parameter("bias", bias, false);
    // 2^53 + 1: a Double does not hold it.
    m.register_buffer("steps", torch::tensor({int64_t{9007199254740993}, int64_t{1}}));
    m.register_buffer("scale", torch::tensor({2.0f, 0.5f}));
    // As a scripted LSTM keeps its weights in _flat_weights.
    m.register_attribute("flat", c10::ListType::create(c10::TensorType::get()),
                         c10::List<at::Tensor>({bias, m.attr("scale").toTensor()}));
    m.define(R"JIT(
def forward(self, x):
    y = self.second.forward(self.first.forward(x))
    return y * self.flat[1] + self.flat[0]
def pick(self, x):
    return torch.index_select(x, 1, self.steps[1:])
def own_list(self):
    a: List[Any] = []
    a.append(1)
    a.append(a)
    return a
def deep_list(self, n: int):
    a: List[Any] = []
    for i in range(n):
        b: List[Any] = []
        b.append(a)
        a = b
    return a
def zero_byte(self, a: str, b: str):
    return a + chr(0) + b
)JIT");
    m.train(true);
    m.save(argv[1]);

    auto unit2 = std::make_shared<torch::jit::CompilationUnit>();
    torch::jit::Module cell("__torch__.Cell", unit2);
    cell.register_parameter("weight", leaf(torch::tensor({2.0f, -1.0f})), false);
    cell.register_attribute("training", c10::BoolType::get(), true);
    cell.define(R"JIT(
def forward(self, x):
    return x * self.weight
def __getstate__(self):
    return (self.weight, self.training)
def __setstate__(self, state: Tuple[Tensor, bool]):
    self.weight = state[0]
    self.training = state[1]
)JIT");
    torch::jit::Module top("__torch__.Top", unit2);
    top.register_module("cell", cell);
    top.register_parameter("gain", leaf(torch::tensor({0.5f, 4.0f})), false);
    top.define("def forward(self, x):\n    return self.cell.forward(x) * self.gain\n");
    top.save(argv[2]);
    return 0;
}
