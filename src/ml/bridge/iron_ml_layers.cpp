// iron_ml_layers.cpp -- the built-in torch::nn layers behind the ml
// module's layer objects (stdlib/ml_nn.iron). A layer is made from its
// kind and its options packed as integers and floats in the order the
// Iron options object writes them (MlLayerPack), and run by forward on
// one or more tensors. The layer is upstream's own Impl class, so its
// initialization, its random number use and its archive layout are
// upstream's.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

using namespace iron_ml;

namespace {

// The packed options, read in order.
struct Pack {
    const int64_t *ints;
    int64_t n_ints;
    const double *floats;
    int64_t n_floats;
    IronMlTensor *const *tensors;
    int64_t n_tensors;
    int64_t ii = 0, fi = 0, ti = 0;

    int64_t i() {
        if (ii >= n_ints) throw ArgumentError{"the layer options are short of integers"};
        return ints[ii++];
    }
    bool b() { return i() != 0; }
    // An optional tensor (a weight): undefined when absent.
    torch::Tensor t() {
        if (ti >= n_tensors) throw ArgumentError{"the layer options are short of tensors"};
        IronMlTensor *h = tensors[ti++];
        return h ? h->tensor : torch::Tensor();
    }
    double f() {
        if (fi >= n_floats) throw ArgumentError{"the layer options are short of numbers"};
        return floats[fi++];
    }
    // A list: its length, then its items.
    std::vector<int64_t> list() {
        int64_t n = i();
        if (n < 0 || n > n_ints - ii) throw ArgumentError{"the layer options hold a bad list"};
        std::vector<int64_t> v(ints + ii, ints + ii + n);
        ii += n;
        return v;
    }
    template <size_t N>
    torch::ExpandingArray<N> arr() {
        auto v = list();
        if (v.size() == 1) return torch::ExpandingArray<N>(v[0]);
        if (v.size() != N)
            throw ArgumentError{"expected " + std::to_string(N) + " sizes, got " +
                                std::to_string(v.size())};
        return torch::ExpandingArray<N>(v);
    }
    void done() const {
        if (ii != n_ints || fi != n_floats || ti != n_tensors)
            throw ArgumentError{"the layer options are too long"};
    }
};

template <typename V>
V reduction_of(int64_t code) {
    switch (code) {
        case 0: return torch::kNone;
        case 1: return torch::kMean;
        case 2: return torch::kSum;
        default: throw ArgumentError{"unknown reduction " + std::to_string(code)};
    }
}

template <typename V>
V padding_mode_of(int64_t code) {
    switch (code) {
        case 0: return torch::kZeros;
        case 1: return torch::kReflect;
        case 2: return torch::kReplicate;
        case 3: return torch::kCircular;
        default: throw ArgumentError{"unknown padding mode " + std::to_string(code)};
    }
}

template <size_t D, typename Options>
Options conv_options(Pack &p) {
    int64_t in = p.i(), out = p.i();
    auto kernel = p.arr<D>();
    Options o(in, out, kernel);
    o.stride(p.arr<D>());
    o.padding(p.arr<D>());
    o.dilation(p.arr<D>());
    o.groups(p.i());
    o.bias(p.b());
    o.padding_mode(padding_mode_of<typename Options::padding_mode_t>(p.i()));
    return o;
}

template <typename Options>
Options batch_norm_options(Pack &p) {
    Options o(p.i());
    o.eps(p.f());
    bool has_momentum = p.b();
    double momentum = p.f();
    o.momentum(has_momentum ? std::optional<double>(momentum) : std::nullopt);
    o.affine(p.b());
    o.track_running_stats(p.b());
    return o;
}

template <typename Options>
Options rnn_options(Pack &p) {
    int64_t input_size = p.i(), hidden_size = p.i();
    Options o(input_size, hidden_size);
    o.num_layers(p.i());
    o.bias(p.b());
    o.batch_first(p.b());
    o.dropout(p.f());
    o.bidirectional(p.b());
    return o;
}

std::shared_ptr<torch::nn::Module> make_layer(int32_t kind, Pack &p) {
    namespace nn = torch::nn;
    std::shared_ptr<torch::nn::Module> m;
    switch (kind) {
        case IRON_ML_LAYER_LINEAR: {
            int64_t in = p.i(), out = p.i();
            m = nn::Linear(nn::LinearOptions(in, out).bias(p.b())).ptr();
            break;
        }
        case IRON_ML_LAYER_CONV1D:
            m = nn::Conv1d(conv_options<1, nn::Conv1dOptions>(p)).ptr();
            break;
        case IRON_ML_LAYER_CONV2D:
            m = nn::Conv2d(conv_options<2, nn::Conv2dOptions>(p)).ptr();
            break;
        case IRON_ML_LAYER_CONV3D:
            m = nn::Conv3d(conv_options<3, nn::Conv3dOptions>(p)).ptr();
            break;
        case IRON_ML_LAYER_BATCH_NORM1D:
            m = nn::BatchNorm1d(batch_norm_options<nn::BatchNormOptions>(p)).ptr();
            break;
        case IRON_ML_LAYER_BATCH_NORM2D:
            m = nn::BatchNorm2d(batch_norm_options<nn::BatchNormOptions>(p)).ptr();
            break;
        case IRON_ML_LAYER_BATCH_NORM3D:
            m = nn::BatchNorm3d(batch_norm_options<nn::BatchNormOptions>(p)).ptr();
            break;
        case IRON_ML_LAYER_LAYER_NORM: {
            auto shape = p.list();
            nn::LayerNormOptions o(shape);
            o.eps(p.f());
            o.elementwise_affine(p.b());
            m = nn::LayerNorm(o).ptr();
            break;
        }
        case IRON_ML_LAYER_GROUP_NORM: {
            int64_t groups = p.i(), channels = p.i();
            nn::GroupNormOptions o(groups, channels);
            o.eps(p.f());
            o.affine(p.b());
            m = nn::GroupNorm(o).ptr();
            break;
        }
        case IRON_ML_LAYER_DROPOUT:
            m = nn::Dropout(nn::DropoutOptions(p.f())).ptr();
            break;
        case IRON_ML_LAYER_DROPOUT2D:
            m = nn::Dropout2d(nn::Dropout2dOptions(p.f())).ptr();
            break;
        case IRON_ML_LAYER_EMBEDDING: {
            int64_t num = p.i(), dim = p.i();
            nn::EmbeddingOptions o(num, dim);
            bool has_padding = p.b();
            int64_t padding = p.i();
            if (has_padding) o.padding_idx(padding);
            m = nn::Embedding(o).ptr();
            break;
        }
        case IRON_ML_LAYER_RELU: m = nn::ReLU().ptr(); break;
        case IRON_ML_LAYER_LEAKY_RELU:
            m = nn::LeakyReLU(nn::LeakyReLUOptions().negative_slope(p.f())).ptr();
            break;
        case IRON_ML_LAYER_GELU:
            m = nn::GELU(nn::GELUOptions().approximate(p.b() ? "tanh" : "none")).ptr();
            break;
        case IRON_ML_LAYER_TANH: m = nn::Tanh().ptr(); break;
        case IRON_ML_LAYER_SIGMOID: m = nn::Sigmoid().ptr(); break;
        case IRON_ML_LAYER_SOFTMAX: m = nn::Softmax(nn::SoftmaxOptions(p.i())).ptr(); break;
        case IRON_ML_LAYER_LOG_SOFTMAX:
            m = nn::LogSoftmax(nn::LogSoftmaxOptions(p.i())).ptr();
            break;
        case IRON_ML_LAYER_IDENTITY: m = nn::Identity().ptr(); break;
        case IRON_ML_LAYER_FLATTEN: {
            int64_t start = p.i(), end = p.i();
            m = nn::Flatten(nn::FlattenOptions().start_dim(start).end_dim(end)).ptr();
            break;
        }
        case IRON_ML_LAYER_MAX_POOL2D: {
            nn::MaxPool2dOptions o(p.arr<2>());
            auto stride = p.list();
            if (!stride.empty()) o.stride(stride.size() == 1 ? torch::ExpandingArray<2>(stride[0])
                                                             : torch::ExpandingArray<2>(stride));
            o.padding(p.arr<2>());
            o.dilation(p.arr<2>());
            o.ceil_mode(p.b());
            m = nn::MaxPool2d(o).ptr();
            break;
        }
        case IRON_ML_LAYER_AVG_POOL2D: {
            nn::AvgPool2dOptions o(p.arr<2>());
            auto stride = p.list();
            if (!stride.empty()) o.stride(stride.size() == 1 ? torch::ExpandingArray<2>(stride[0])
                                                             : torch::ExpandingArray<2>(stride));
            o.padding(p.arr<2>());
            o.ceil_mode(p.b());
            o.count_include_pad(p.b());
            m = nn::AvgPool2d(o).ptr();
            break;
        }
        case IRON_ML_LAYER_LSTM: m = nn::LSTM(rnn_options<nn::LSTMOptions>(p)).ptr(); break;
        case IRON_ML_LAYER_GRU: m = nn::GRU(rnn_options<nn::GRUOptions>(p)).ptr(); break;
        case IRON_ML_LAYER_MSE_LOSS:
            m = nn::MSELoss(nn::MSELossOptions().reduction(
                                reduction_of<nn::MSELossOptions::reduction_t>(p.i())))
                    .ptr();
            break;
        case IRON_ML_LAYER_L1_LOSS:
            m = nn::L1Loss(nn::L1LossOptions().reduction(
                               reduction_of<nn::L1LossOptions::reduction_t>(p.i())))
                    .ptr();
            break;
        case IRON_ML_LAYER_CROSS_ENTROPY_LOSS: {
            nn::CrossEntropyLossOptions o;
            o.reduction(reduction_of<nn::CrossEntropyLossOptions::reduction_t>(p.i()));
            o.ignore_index(p.i());
            o.label_smoothing(p.f());
            o.weight(p.t());
            m = nn::CrossEntropyLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_NLL_LOSS: {
            nn::NLLLossOptions o;
            o.reduction(reduction_of<nn::NLLLossOptions::reduction_t>(p.i()));
            o.ignore_index(p.i());
            o.weight(p.t());
            m = nn::NLLLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_BCE_WITH_LOGITS_LOSS: {
            nn::BCEWithLogitsLossOptions o;
            o.reduction(reduction_of<nn::BCEWithLogitsLossOptions::reduction_t>(p.i()));
            o.weight(p.t());
            o.pos_weight(p.t());
            m = nn::BCEWithLogitsLoss(o).ptr();
            break;
        }
        default: throw ArgumentError{"unknown layer kind " + std::to_string(kind)};
    }
    p.done();
    return m;
}

void expect_inputs(const std::vector<at::Tensor> &in, size_t lo, size_t hi) {
    if (in.size() < lo || in.size() > hi)
        throw ArgumentError{"the layer takes " + std::to_string(lo) +
                            (lo == hi ? "" : " to " + std::to_string(hi)) + " tensors, got " +
                            std::to_string(in.size())};
}

// One input, one output: every layer whose forward is Tensor -> Tensor.
template <typename Impl>
bool unary(torch::nn::Module *m, const std::vector<at::Tensor> &in, std::vector<at::Tensor> &out) {
    auto *l = dynamic_cast<Impl *>(m);
    if (!l) return false;
    expect_inputs(in, 1, 1);
    out.push_back(l->forward(in[0]));
    return true;
}

// Two inputs (input, target), one output: the losses.
template <typename Impl>
bool binary(torch::nn::Module *m, const std::vector<at::Tensor> &in, std::vector<at::Tensor> &out) {
    auto *l = dynamic_cast<Impl *>(m);
    if (!l) return false;
    expect_inputs(in, 2, 2);
    out.push_back(l->forward(in[0], in[1]));
    return true;
}

std::vector<at::Tensor> run_layer(torch::nn::Module *m, const std::vector<at::Tensor> &in) {
    namespace nn = torch::nn;
    std::vector<at::Tensor> out;
    if (unary<nn::LinearImpl>(m, in, out) || unary<nn::Conv1dImpl>(m, in, out) ||
        unary<nn::Conv2dImpl>(m, in, out) || unary<nn::Conv3dImpl>(m, in, out) ||
        unary<nn::BatchNorm1dImpl>(m, in, out) || unary<nn::BatchNorm2dImpl>(m, in, out) ||
        unary<nn::BatchNorm3dImpl>(m, in, out) || unary<nn::LayerNormImpl>(m, in, out) ||
        unary<nn::GroupNormImpl>(m, in, out) || unary<nn::DropoutImpl>(m, in, out) ||
        unary<nn::Dropout2dImpl>(m, in, out) || unary<nn::EmbeddingImpl>(m, in, out) ||
        unary<nn::ReLUImpl>(m, in, out) || unary<nn::LeakyReLUImpl>(m, in, out) ||
        unary<nn::GELUImpl>(m, in, out) || unary<nn::TanhImpl>(m, in, out) ||
        unary<nn::SigmoidImpl>(m, in, out) || unary<nn::SoftmaxImpl>(m, in, out) ||
        unary<nn::LogSoftmaxImpl>(m, in, out) || unary<nn::IdentityImpl>(m, in, out) ||
        unary<nn::FlattenImpl>(m, in, out) || unary<nn::MaxPool2dImpl>(m, in, out) ||
        unary<nn::AvgPool2dImpl>(m, in, out) || binary<nn::MSELossImpl>(m, in, out) ||
        binary<nn::L1LossImpl>(m, in, out) || binary<nn::CrossEntropyLossImpl>(m, in, out) ||
        binary<nn::NLLLossImpl>(m, in, out) || binary<nn::BCEWithLogitsLossImpl>(m, in, out))
        return out;
    if (auto *l = dynamic_cast<nn::LSTMImpl *>(m)) {
        // input, or input, h0, c0: output, h_n, c_n.
        expect_inputs(in, 1, 3);
        if (in.size() == 2) throw ArgumentError{"LSTM takes the input, or the input, h0 and c0"};
        auto r = in.size() == 3 ? l->forward(in[0], std::make_tuple(in[1], in[2])) : l->forward(in[0]);
        out.push_back(std::get<0>(r));
        out.push_back(std::get<0>(std::get<1>(r)));
        out.push_back(std::get<1>(std::get<1>(r)));
        return out;
    }
    if (auto *l = dynamic_cast<nn::GRUImpl *>(m)) {
        // input, or input, h0: output, h_n.
        expect_inputs(in, 1, 2);
        auto r = in.size() == 2 ? l->forward(in[0], in[1]) : l->forward(in[0]);
        out.push_back(std::get<0>(r));
        out.push_back(std::get<1>(r));
        return out;
    }
    throw ArgumentError{"the module '" + m->name() + "' has no built-in forward"};
}

}  // namespace

extern "C" {

IronMlStatus iron_ml_layer_new(int32_t kind, const int64_t *ints, int64_t n_ints,
                               const double *floats, int64_t n_floats,
                               IronMlTensor *const *tensors, int64_t n_tensors, IronMlModule **out,
                               char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlModule> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        check_buffer(ints, n_ints);
        check_buffer(floats, n_floats);
        check_buffer(tensors, n_tensors);
        Pack p{ints, n_ints, floats, n_floats, tensors, n_tensors};
        made.reset(new_module(make_layer(kind, p)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_layer_forward(IronMlModule *m, IronMlTensor *const *inputs, int64_t n,
                                   IronMlTensor ***out, int64_t *count, char **message) {
    return produce_list(out, count, message, [&] {
        if (!m || !m->module) throw ArgumentError{"the module is not a module"};
        return run_layer(m->module.get(), tensor_list(inputs, n));
    });
}

}  // extern "C"
