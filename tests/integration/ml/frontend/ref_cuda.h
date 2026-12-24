// ref_cuda.h -- what every native side here shares for a run on a CUDA
// device (#2812): the device argument, the device in a printed line, and
// the bridge's treatment of cuDNN.
#ifndef IRON_ML_FRONTEND_REF_CUDA_H
#define IRON_ML_FRONTEND_REF_CUDA_H

#include <torch/torch.h>

// IRON_REF_CUDA_PACKAGE: run_frontend.sh defines it when the package has
// libtorch_cuda.so, which holds the functions the cuDNN part below calls.
#if defined(IRON_REF_CUDA_PACKAGE)
#include <ATen/native/transformers/attention.h>
#include <ATen/native/transformers/cuda/sdp_utils.h>
#include <ATen/native/transformers/sdp_utils_cpp.h>
#endif

#include <cstdint>
#include <optional>
#include <string>

#if defined(__linux__) && defined(IRON_REF_CUDA_PACKAGE)
#include <dlfcn.h>
#endif

namespace iron_ref {

#if defined(__linux__) && defined(IRON_REF_CUDA_PACKAGE)
// As the bridge (src/ml/bridge/iron_ml_bridge.cpp): a CUDA package that
// has cuDNN's front library and not the libraries it loads runs without
// cuDNN, on LibTorch's own CUDA kernels, and scaled dot-product attention
// picks its kernel without asking cuDNN for its version. A native side
// that left cuDNN on would abort in the first convolution, where the Iron
// side runs; both sides must take the same kernels to be compared.
inline int64_t sdp_choice_without_cudnn(const at::Tensor &query, const at::Tensor &key, const at::Tensor &value,
                                        const std::optional<at::Tensor> &attn_mask, double dropout_p,
                                        bool is_causal, std::optional<double> /*scale*/, bool enable_gqa) {
    auto &ctx = at::globalContext();
    sdp::sdp_params params{query, key, value, attn_mask, dropout_p, is_causal, enable_gqa};
    params = sdp::normalize_unbatched_input(params);
    if (ctx.userEnabledFlashSDP() && sdp::can_use_flash_attention(params, false))
        return static_cast<int64_t>(sdp::SDPBackend::flash_attention);
    if (ctx.userEnabledMemEfficientSDP() && sdp::can_use_mem_efficient_attention(params, false))
        return static_cast<int64_t>(sdp::SDPBackend::efficient_attention);
    TORCH_CHECK(ctx.userEnabledMathSDP(),
                "no scaled dot-product attention kernel is enabled for these inputs (cuDNN is not installed)");
    return static_cast<int64_t>(sdp::SDPBackend::math);
}

struct CudnnCheck {
    CudnnCheck() {
        void *front = dlopen("libcudnn.so.9", RTLD_LAZY | RTLD_NOLOAD);
        if (!front) return;
        void *graph = dlopen("libcudnn_graph.so.9", RTLD_LAZY);
        if (graph) {
            dlclose(graph);
        } else {
            at::globalContext().setUserEnabledCuDNN(false);
            at::globalContext().setSDPUseCuDNN(false);
            at::native::_fused_sdp_choice_stub.set_cuda_dispatch_ptr(&sdp_choice_without_cudnn);
        }
        dlclose(front);
    }
};
inline CudnnCheck g_cudnn_check;
#endif

// The device a program was given as argument `index` (cpu without one).
inline torch::Device device(int argc, char **argv, int index) {
    return torch::Device(argc > index ? argv[index] : "cpu");
}

// What a printed tensor says about where it is: nothing on the CPU, so the
// CPU output is what it was, and ` device=cuda:0` on a CUDA device, so a
// line of a GPU run shows that its tensor was there.
inline std::string on(const torch::Tensor &t) {
    return t.device().is_cpu() ? std::string() : " device=" + t.device().str();
}

}  // namespace iron_ref

#endif
