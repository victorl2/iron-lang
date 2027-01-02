// write_jit_cudnn.cpp -- writes jit_cudnn_2_15.pt, a TorchScript module whose
// methods reach cuDNN on a CUDA device without asking LibTorch's cuDNN switch
// (#2927): aten::_convolution with cudnn_enabled=True, as torch.jit.trace
// records every convolution (and the older schema of it), cuDNN's own
// operators named in a graph, and the operators of quantized tensors. Its
// forward is what optimize_for_inference turns into cudnn_convolution_relu
// and cudnn_convolution_add_relu. gpu/jit_cudnn.iron reads it. Native
// LibTorch C++, no bridge; written with the LibTorch 2.15.0 CPU package.
// A second file, jit_cudnn_joined_2_15.pt, is a module of two arguments whose
// forward is relu(conv2d(x) + z), which optimize_for_inference turns into
// cudnn_convolution_add_relu whatever z is then given (#4174).
// Every value is a small integer, so that sums and products are exact.
//
//   c++ -std=c++20 -I$L/include -I$L/include/torch/csrc/api/include \
//       write_jit_cudnn.cpp -o write_jit_cudnn -L$L/lib -ltorch -ltorch_cpu -lc10 \
//       -Wl,-rpath,$L/lib && ./write_jit_cudnn jit_cudnn_2_15.pt jit_cudnn_joined_2_15.pt
#include <torch/script.h>

#include <cstdio>

int main(int argc, char **argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: write_jit_cudnn FILE JOINED_FILE\n");
        return 2;
    }
    // Integers in -3..3 from a fixed pattern.
    auto small = [](std::vector<int64_t> sizes, int64_t salt) {
        int64_t n = 1;
        for (int64_t s : sizes) n *= s;
        return ((torch::arange(n) * 5 + salt) % 7 - 3).to(torch::kFloat32).reshape(sizes);
    };
    torch::jit::Module m("__torch__.Cudnn");
    m.register_attribute("training", c10::BoolType::get(), true);
    m.register_parameter("w", small({4, 3, 3, 3}, 1), false);
    m.register_parameter("b", small({4}, 2), false);
    m.register_parameter("w1", small({4, 3, 3}, 3), false);
    m.register_parameter("w3", small({2, 3, 2, 2, 2}, 4), false);
    m.register_buffer("mean", torch::zeros({3}));
    m.register_buffer("var", torch::ones({3}));
    m.define(R"JIT(
def forward(self, x):
    y = torch.relu(torch.conv2d(x, self.w, self.b, [1, 1], [1, 1], [1, 1], 1))
    z = torch.relu(torch.conv2d(x, self.w, self.b, [1, 1], [1, 1], [1, 1], 1) + y)
    return z

def traced_conv2d(self, x):
    return torch._convolution(x, self.w, self.b, [1, 1], [1, 1], [1, 1], False, [0, 0], 1, False, False, True, True)
def traced_conv2d_old(self, x):
    return torch._convolution(x, self.w, self.b, [2, 2], [1, 1], [1, 1], False, [0, 0], 1, False, False, True)
def traced_conv2d_dilated(self, x):
    return torch._convolution(x, self.w, None, [1, 1], [2, 2], [2, 2], False, [0, 0], 1, False, False, True, True)
def traced_conv2d_depthwise(self, x):
    return torch._convolution(x, self.w[:3, :1], None, [1, 1], [1, 1], [1, 1], False, [0, 0], 3, False, False, True, True)
def traced_conv_transpose2d(self, x):
    return torch._convolution(x, self.w.transpose(0, 1), None, [2, 2], [1, 1], [1, 1], True, [1, 1], 1, False, False, True, True)
def traced_conv1d(self, x):
    return torch._convolution(x[:, :, 0], self.w1, self.b, [1], [1], [1], False, [0], 1, False, False, True, True)
def traced_conv3d(self, x):
    return torch._convolution(x.unsqueeze(2).repeat([1, 1, 4, 1, 1]), self.w3, None, [1, 1, 1], [0, 0, 0], [1, 1, 1], False, [0, 0, 0], 1, False, False, True, True)
def traced_batch_norm(self, x):
    return torch.batch_norm(x, None, None, self.mean, self.var, False, 0.1, 1e-5, True)

def fused_relu(self, x):
    return torch.cudnn_convolution_relu(x, self.w, self.b, [1, 1], [1, 1], [1, 1], 1)
def fused_relu_plain(self, x):
    return torch.relu(torch.conv2d(x, self.w, self.b, [1, 1], [1, 1], [1, 1], 1))
def fused_add_relu(self, x):
    return torch.cudnn_convolution_add_relu(x, self.w, x[:, :1].repeat([1, 4, 1, 1]), 2, None, [1, 1], [1, 1], [1, 1], 1)
def fused_add_relu_plain(self, x):
    return torch.relu(torch.conv2d(x, self.w, None, [1, 1], [1, 1], [1, 1], 1) + 2 * x[:, :1].repeat([1, 4, 1, 1]))
def fused_add_relu_no_alpha(self, x):
    return torch.cudnn_convolution_add_relu(x, self.w, x[:, :1].repeat([1, 4, 1, 1]), None, self.b, [1, 1], [1, 1], [1, 1], 1)
def fused_add_relu_no_alpha_plain(self, x):
    return torch.relu(torch.conv2d(x, self.w, self.b, [1, 1], [1, 1], [1, 1], 1) + x[:, :1].repeat([1, 4, 1, 1]))

def cudnn_convolution(self, x):
    return torch.cudnn_convolution(x, self.w, [1, 1], [1, 1], [1, 1], 1, False, True, False)
def cudnn_convolution_transpose(self, x):
    return torch.cudnn_convolution_transpose(x, self.w.transpose(0, 1).contiguous(), [1, 1], [0, 0], [1, 1], [1, 1], 1, False, True, False)
def cudnn_batch_norm(self, x):
    return torch.cudnn_batch_norm(x, self.var, self.mean, self.mean.clone(), self.var.clone(), True, 0.1, 1e-5)[0]
def cudnn_grid_sampler(self, x):
    return torch.cudnn_grid_sampler(x, torch.zeros([x.size(0), 2, 2, 2], dtype=x.dtype, device=x.device))
def cudnn_affine_grid_generator(self, x):
    return torch.cudnn_affine_grid_generator(x[:, :2, :1, :3].reshape([-1, 2, 3]), x.size(0), 3, 4, 4)
def quantized_max_pool2d(self, x):
    q = torch.quantize_per_tensor(x, 1.0, 0, 12)
    return torch.dequantize(torch.quantized_max_pool2d(q, [2, 2], [2, 2], [0, 0], [1, 1], False))
)JIT");
    m.save(argv[1]);
    torch::jit::Module joined("__torch__.Joined");
    joined.register_attribute("training", c10::BoolType::get(), true);
    joined.register_parameter("w", small({4, 3, 3, 3}, 1), false);
    joined.register_parameter("b", small({4}, 2), false);
    joined.define(R"JIT(
def forward(self, x, z):
    return torch.relu(torch.conv2d(x, self.w, self.b, [1, 1], [1, 1], [1, 1], 1) + z)
)JIT");
    joined.save(argv[2]);
    return 0;
}
