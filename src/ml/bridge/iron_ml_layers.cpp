// iron_ml_layers.cpp -- the built-in torch::nn layers behind the ml
// module's layer objects (stdlib/ml_nn.iron). A layer is made from its
// kind and its options packed as integers and floats in the order the
// Iron options object writes them (MlLayerPack), and run by forward on
// one or more tensors, or by call for a forward with optional tensors or
// plain arguments and for a layer's other methods. The layer is upstream's
// own Impl class, so its initialization, its random number use and its
// archive layout are upstream's.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <typeindex>
#include <unordered_map>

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
    // A list of numbers: its length among the integers, its items among
    // the floats.
    std::vector<double> flist() {
        int64_t n = i();
        if (n < 0 || n > n_floats - fi) throw ArgumentError{"the layer options hold a bad list"};
        std::vector<double> v(floats + fi, floats + fi + n);
        fi += n;
        return v;
    }
    // A list whose items may be absent: its length, then a flag and a
    // value for each item.
    std::vector<std::optional<int64_t>> opt_list() {
        int64_t n = i();
        if (n < 0 || n > (n_ints - ii) / 2) throw ArgumentError{"the layer options hold a bad list"};
        std::vector<std::optional<int64_t>> v;
        for (int64_t k = 0; k < n; k++) {
            bool has = b();
            int64_t value = i();
            v.push_back(has ? std::optional<int64_t>(value) : std::nullopt);
        }
        return v;
    }
    std::optional<int64_t> opt_i() {
        bool has = b();
        int64_t value = i();
        return has ? std::optional<int64_t>(value) : std::nullopt;
    }
    std::optional<double> opt_f() {
        bool has = b();
        double value = f();
        return has ? std::optional<double>(value) : std::nullopt;
    }
    std::optional<bool> opt_b() {
        bool has = b();
        bool value = b();
        return has ? std::optional<bool>(value) : std::nullopt;
    }
    template <size_t N>
    torch::ExpandingArrayWithOptionalElem<N> opt_arr() {
        auto v = opt_list();
        if (v.size() == 1) return torch::ExpandingArrayWithOptionalElem<N>(v[0]);
        if (v.size() != N)
            throw ArgumentError{"expected " + std::to_string(N) + " sizes, got " +
                                std::to_string(v.size())};
        return torch::ExpandingArrayWithOptionalElem<N>(v);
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

template <size_t N>
torch::ExpandingArray<N> expand(const std::vector<int64_t> &v) {
    if (v.size() == 1) return torch::ExpandingArray<N>(v[0]);
    if (v.size() != N)
        throw ArgumentError{"expected " + std::to_string(N) + " sizes, got " +
                            std::to_string(v.size())};
    return torch::ExpandingArray<N>(v);
}

template <size_t D, typename Options>
Options conv_transpose_options(Pack &p) {
    int64_t in = p.i(), out = p.i();
    auto kernel = p.arr<D>();
    Options o(in, out, kernel);
    o.stride(p.arr<D>());
    o.padding(p.arr<D>());
    o.output_padding(p.arr<D>());
    o.groups(p.i());
    o.bias(p.b());
    o.dilation(p.arr<D>());
    o.padding_mode(padding_mode_of<typename Options::padding_mode_t>(p.i()));
    return o;
}

// kernel_size, stride (empty: the kernel size), padding, ceil_mode,
// count_include_pad.
template <size_t D, typename Options>
Options avg_pool_options(Pack &p) {
    Options o(p.arr<D>());
    auto stride = p.list();
    if (!stride.empty()) o.stride(expand<D>(stride));
    o.padding(p.arr<D>());
    o.ceil_mode(p.b());
    o.count_include_pad(p.b());
    return o;
}

template <size_t D, typename Options>
Options max_pool_options(Pack &p) {
    Options o(p.arr<D>());
    auto stride = p.list();
    if (!stride.empty()) o.stride(expand<D>(stride));
    o.padding(p.arr<D>());
    o.dilation(p.arr<D>());
    o.ceil_mode(p.b());
    return o;
}

template <size_t D, typename Options>
Options max_unpool_options(Pack &p) {
    Options o(p.arr<D>());
    auto stride = p.list();
    if (!stride.empty()) o.stride(expand<D>(stride));
    o.padding(p.arr<D>());
    return o;
}

template <size_t D, typename Options>
Options lp_pool_options(Pack &p) {
    double norm_type = p.f();
    Options o(norm_type, p.arr<D>());
    auto stride = p.list();
    if (!stride.empty()) o.stride(expand<D>(stride));
    o.ceil_mode(p.b());
    return o;
}

// The nonlinearity of RNN and RNNCell: 0 tanh (upstream's default), 1 relu.
bool rnn_relu(int64_t code) {
    if (code != 0 && code != 1) throw ArgumentError{"unknown nonlinearity"};
    return code == 1;
}

// kernel_size, output_size and output_ratio (each empty for none).
template <size_t D, typename Options>
Options fractional_max_pool_options(Pack &p) {
    Options o(p.arr<D>());
    auto size = p.list();
    if (!size.empty()) o.output_size(expand<D>(size));
    auto ratio = p.flist();
    if (ratio.size() == 1) {
        o.output_ratio(torch::ExpandingArray<D, double>(ratio[0]));
    } else if (!ratio.empty()) {
        if (ratio.size() != D)
            throw ArgumentError{"expected " + std::to_string(D) + " ratios, got " +
                                std::to_string(ratio.size())};
        o.output_ratio(torch::ExpandingArray<D, double>(ratio));
    }
    return o;
}

torch::nn::InstanceNormOptions instance_norm_options(Pack &p) {
    torch::nn::InstanceNormOptions o(p.i());
    o.eps(p.f());
    o.momentum(p.f());
    o.affine(p.b());
    o.track_running_stats(p.b());
    return o;
}

torch::nn::activation_t activation_of(int64_t code) {
    switch (code) {
        case 0: return torch::kReLU;
        case 1: return torch::kGELU;
        default: throw ArgumentError{"unknown activation " + std::to_string(code)};
    }
}

// d_model, nhead, dim_feedforward, activation; dropout.
template <typename Options>
Options transformer_layer_options(Pack &p) {
    int64_t d_model = p.i(), nhead = p.i();
    Options o(d_model, nhead);
    o.dim_feedforward(p.i());
    o.dropout(p.f());
    o.activation(activation_of(p.i()));
    return o;
}

// The final normalization of an encoder or decoder: the options of a
// LayerNorm, with a flag after its shape.
template <typename Options>
void transformer_norm(Pack &p, Options &o) {
    auto shape = p.list();
    bool has = p.b();
    double eps = p.f();
    bool affine = p.b();
    if (!has) return;
    o.norm(torch::nn::AnyModule(
        torch::nn::LayerNorm(torch::nn::LayerNormOptions(shape).eps(eps).elementwise_affine(affine))));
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
        case IRON_ML_LAYER_MULTIHEAD_ATTENTION: {
            int64_t embed = p.i(), heads = p.i();
            nn::MultiheadAttentionOptions o(embed, heads);
            o.dropout(p.f());
            o.bias(p.b());
            o.add_bias_kv(p.b());
            o.add_zero_attn(p.b());
            if (auto kdim = p.opt_i()) o.kdim(*kdim);
            if (auto vdim = p.opt_i()) o.vdim(*vdim);
            m = nn::MultiheadAttention(o).ptr();
            break;
        }
        case IRON_ML_LAYER_TRANSFORMER_ENCODER_LAYER: {
            m = nn::TransformerEncoderLayer(transformer_layer_options<nn::TransformerEncoderLayerOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_TRANSFORMER_DECODER_LAYER: {
            m = nn::TransformerDecoderLayer(transformer_layer_options<nn::TransformerDecoderLayerOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_TRANSFORMER_ENCODER: {
            auto layer = transformer_layer_options<nn::TransformerEncoderLayerOptions>(p);
            nn::TransformerEncoderOptions o(layer, p.i());
            transformer_norm(p, o);
            m = nn::TransformerEncoder(o).ptr();
            break;
        }
        case IRON_ML_LAYER_TRANSFORMER_DECODER: {
            auto layer = transformer_layer_options<nn::TransformerDecoderLayerOptions>(p);
            nn::TransformerDecoderOptions o(layer, p.i());
            transformer_norm(p, o);
            m = nn::TransformerDecoder(o).ptr();
            break;
        }
        case IRON_ML_LAYER_TRANSFORMER: {
            int64_t d_model = p.i(), nhead = p.i();
            nn::TransformerOptions o(d_model, nhead);
            o.num_encoder_layers(p.i());
            o.num_decoder_layers(p.i());
            o.dim_feedforward(p.i());
            o.dropout(p.f());
            o.activation(activation_of(p.i()));
            m = nn::Transformer(o).ptr();
            break;
        }
        case IRON_ML_LAYER_RNN: {
            int64_t input_size = p.i(), hidden_size = p.i();
            nn::RNNOptions o(input_size, hidden_size);
            o.num_layers(p.i());
            if (rnn_relu(p.i())) o.nonlinearity(torch::kReLU);
            o.bias(p.b());
            o.batch_first(p.b());
            o.dropout(p.f());
            o.bidirectional(p.b());
            m = nn::RNN(o).ptr();
            break;
        }
        case IRON_ML_LAYER_RNN_CELL: {
            int64_t input_size = p.i(), hidden_size = p.i();
            nn::RNNCellOptions o(input_size, hidden_size);
            o.bias(p.b());
            if (rnn_relu(p.i())) o.nonlinearity(torch::kReLU);
            m = nn::RNNCell(o).ptr();
            break;
        }
        case IRON_ML_LAYER_LSTM_CELL: {
            int64_t input_size = p.i(), hidden_size = p.i();
            m = nn::LSTMCell(nn::LSTMCellOptions(input_size, hidden_size).bias(p.b())).ptr();
            break;
        }
        case IRON_ML_LAYER_GRU_CELL: {
            int64_t input_size = p.i(), hidden_size = p.i();
            m = nn::GRUCell(nn::GRUCellOptions(input_size, hidden_size).bias(p.b())).ptr();
            break;
        }
        case IRON_ML_LAYER_CONV_TRANSPOSE1D: {
            m = nn::ConvTranspose1d(conv_transpose_options<1, nn::ConvTranspose1dOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_CONV_TRANSPOSE2D: {
            m = nn::ConvTranspose2d(conv_transpose_options<2, nn::ConvTranspose2dOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_CONV_TRANSPOSE3D: {
            m = nn::ConvTranspose3d(conv_transpose_options<3, nn::ConvTranspose3dOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_FOLD: {
            auto output_size = p.arr<2>();
            nn::FoldOptions o(output_size, p.arr<2>());
            o.dilation(p.arr<2>());
            o.padding(p.arr<2>());
            o.stride(p.arr<2>());
            m = nn::Fold(o).ptr();
            break;
        }
        case IRON_ML_LAYER_UNFOLD: {
            nn::UnfoldOptions o(p.arr<2>());
            o.dilation(p.arr<2>());
            o.padding(p.arr<2>());
            o.stride(p.arr<2>());
            m = nn::Unfold(o).ptr();
            break;
        }
        case IRON_ML_LAYER_UPSAMPLE: {
            nn::UpsampleOptions o;
            auto size = p.list();
            if (!size.empty()) o.size(size);
            auto scale = p.flist();
            if (!scale.empty()) o.scale_factor(scale);
            switch (p.i()) {
                case 0: o.mode(torch::kNearest); break;
                case 1: o.mode(torch::kLinear); break;
                case 2: o.mode(torch::kBilinear); break;
                case 3: o.mode(torch::kBicubic); break;
                case 4: o.mode(torch::kTrilinear); break;
                default: throw ArgumentError{"unknown upsampling mode"};
            }
            if (auto align = p.opt_b()) o.align_corners(*align);
            m = nn::Upsample(o).ptr();
            break;
        }
        case IRON_ML_LAYER_PIXEL_SHUFFLE: m = nn::PixelShuffle(nn::PixelShuffleOptions(p.i())).ptr(); break;
        case IRON_ML_LAYER_PIXEL_UNSHUFFLE: m = nn::PixelUnshuffle(nn::PixelUnshuffleOptions(p.i())).ptr(); break;
        case IRON_ML_LAYER_UNFLATTEN: {
            int64_t dim = p.i();
            m = nn::Unflatten(nn::UnflattenOptions(dim, p.list())).ptr();
            break;
        }
        case IRON_ML_LAYER_ADAPTIVE_AVG_POOL1D: {
            m = nn::AdaptiveAvgPool1d(nn::AdaptiveAvgPool1dOptions(p.arr<1>())).ptr();
            break;
        }
        case IRON_ML_LAYER_ADAPTIVE_AVG_POOL2D: {
            m = nn::AdaptiveAvgPool2d(nn::AdaptiveAvgPool2dOptions(p.opt_arr<2>())).ptr();
            break;
        }
        case IRON_ML_LAYER_ADAPTIVE_AVG_POOL3D: {
            m = nn::AdaptiveAvgPool3d(nn::AdaptiveAvgPool3dOptions(p.opt_arr<3>())).ptr();
            break;
        }
        case IRON_ML_LAYER_ADAPTIVE_MAX_POOL1D: {
            m = nn::AdaptiveMaxPool1d(nn::AdaptiveMaxPool1dOptions(p.arr<1>())).ptr();
            break;
        }
        case IRON_ML_LAYER_ADAPTIVE_MAX_POOL2D: {
            m = nn::AdaptiveMaxPool2d(nn::AdaptiveMaxPool2dOptions(p.opt_arr<2>())).ptr();
            break;
        }
        case IRON_ML_LAYER_ADAPTIVE_MAX_POOL3D: {
            m = nn::AdaptiveMaxPool3d(nn::AdaptiveMaxPool3dOptions(p.opt_arr<3>())).ptr();
            break;
        }
        case IRON_ML_LAYER_AVG_POOL1D: m = nn::AvgPool1d(avg_pool_options<1, nn::AvgPool1dOptions>(p)).ptr(); break;
        case IRON_ML_LAYER_AVG_POOL3D: {
            auto o = avg_pool_options<3, nn::AvgPool3dOptions>(p);
            if (auto divisor = p.opt_i()) o.divisor_override(*divisor);
            m = nn::AvgPool3d(o).ptr();
            break;
        }
        case IRON_ML_LAYER_MAX_POOL1D: m = nn::MaxPool1d(max_pool_options<1, nn::MaxPool1dOptions>(p)).ptr(); break;
        case IRON_ML_LAYER_MAX_POOL3D: m = nn::MaxPool3d(max_pool_options<3, nn::MaxPool3dOptions>(p)).ptr(); break;
        case IRON_ML_LAYER_MAX_UNPOOL1D: {
            m = nn::MaxUnpool1d(max_unpool_options<1, nn::MaxUnpool1dOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_MAX_UNPOOL2D: {
            m = nn::MaxUnpool2d(max_unpool_options<2, nn::MaxUnpool2dOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_MAX_UNPOOL3D: {
            m = nn::MaxUnpool3d(max_unpool_options<3, nn::MaxUnpool3dOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_LP_POOL1D: m = nn::LPPool1d(lp_pool_options<1, nn::LPPool1dOptions>(p)).ptr(); break;
        case IRON_ML_LAYER_LP_POOL2D: m = nn::LPPool2d(lp_pool_options<2, nn::LPPool2dOptions>(p)).ptr(); break;
        case IRON_ML_LAYER_LP_POOL3D: m = nn::LPPool3d(lp_pool_options<3, nn::LPPool3dOptions>(p)).ptr(); break;
        case IRON_ML_LAYER_FRACTIONAL_MAX_POOL2D: {
            m = nn::FractionalMaxPool2d(fractional_max_pool_options<2, nn::FractionalMaxPool2dOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_FRACTIONAL_MAX_POOL3D: {
            m = nn::FractionalMaxPool3d(fractional_max_pool_options<3, nn::FractionalMaxPool3dOptions>(p)).ptr();
            break;
        }
        case IRON_ML_LAYER_REFLECTION_PAD1D: m = nn::ReflectionPad1d(nn::ReflectionPad1dOptions(p.arr<2>())).ptr(); break;
        case IRON_ML_LAYER_REFLECTION_PAD2D: m = nn::ReflectionPad2d(nn::ReflectionPad2dOptions(p.arr<4>())).ptr(); break;
        case IRON_ML_LAYER_REFLECTION_PAD3D: m = nn::ReflectionPad3d(nn::ReflectionPad3dOptions(p.arr<6>())).ptr(); break;
        case IRON_ML_LAYER_REPLICATION_PAD1D: {
            m = nn::ReplicationPad1d(nn::ReplicationPad1dOptions(p.arr<2>())).ptr();
            break;
        }
        case IRON_ML_LAYER_REPLICATION_PAD2D: {
            m = nn::ReplicationPad2d(nn::ReplicationPad2dOptions(p.arr<4>())).ptr();
            break;
        }
        case IRON_ML_LAYER_REPLICATION_PAD3D: {
            m = nn::ReplicationPad3d(nn::ReplicationPad3dOptions(p.arr<6>())).ptr();
            break;
        }
        case IRON_ML_LAYER_ZERO_PAD1D: m = nn::ZeroPad1d(nn::ZeroPad1dOptions(p.arr<2>())).ptr(); break;
        case IRON_ML_LAYER_ZERO_PAD2D: m = nn::ZeroPad2d(nn::ZeroPad2dOptions(p.arr<4>())).ptr(); break;
        case IRON_ML_LAYER_ZERO_PAD3D: m = nn::ZeroPad3d(nn::ZeroPad3dOptions(p.arr<6>())).ptr(); break;
        case IRON_ML_LAYER_CONSTANT_PAD1D: {
            auto padding = p.arr<2>();
            m = nn::ConstantPad1d(nn::ConstantPad1dOptions(padding, p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_CONSTANT_PAD2D: {
            auto padding = p.arr<4>();
            m = nn::ConstantPad2d(nn::ConstantPad2dOptions(padding, p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_CONSTANT_PAD3D: {
            auto padding = p.arr<6>();
            m = nn::ConstantPad3d(nn::ConstantPad3dOptions(padding, p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_INSTANCE_NORM1D: m = nn::InstanceNorm1d(instance_norm_options(p)).ptr(); break;
        case IRON_ML_LAYER_INSTANCE_NORM2D: m = nn::InstanceNorm2d(instance_norm_options(p)).ptr(); break;
        case IRON_ML_LAYER_INSTANCE_NORM3D: m = nn::InstanceNorm3d(instance_norm_options(p)).ptr(); break;
        case IRON_ML_LAYER_LOCAL_RESPONSE_NORM: {
            nn::LocalResponseNormOptions o(p.i());
            o.alpha(p.f());
            o.beta(p.f());
            o.k(p.f());
            m = nn::LocalResponseNorm(o).ptr();
            break;
        }
        case IRON_ML_LAYER_CROSS_MAP_LRN2D: {
            nn::CrossMapLRN2dOptions o(p.i());
            o.alpha(p.f());
            o.beta(p.f());
            o.k(p.i());
            m = nn::CrossMapLRN2d(o).ptr();
            break;
        }
        case IRON_ML_LAYER_ALPHA_DROPOUT: m = nn::AlphaDropout(nn::AlphaDropoutOptions(p.f())).ptr(); break;
        case IRON_ML_LAYER_FEATURE_ALPHA_DROPOUT: {
            m = nn::FeatureAlphaDropout(nn::FeatureAlphaDropoutOptions(p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_DROPOUT3D: m = nn::Dropout3d(nn::Dropout3dOptions(p.f())).ptr(); break;
        case IRON_ML_LAYER_EMBEDDING_BAG: {
            int64_t num = p.i(), dim = p.i();
            nn::EmbeddingBagOptions o(num, dim);
            if (auto max_norm = p.opt_f()) o.max_norm(*max_norm);
            o.norm_type(p.f());
            o.scale_grad_by_freq(p.b());
            switch (p.i()) {
                case 0: o.mode(torch::kSum); break;
                case 1: o.mode(torch::kMean); break;
                case 2: o.mode(torch::kMax); break;
                default: throw ArgumentError{"unknown embedding bag mode"};
            }
            o.sparse(p.b());
            o.include_last_offset(p.b());
            if (auto padding = p.opt_i()) o.padding_idx(*padding);
            m = nn::EmbeddingBag(o).ptr();
            break;
        }
        case IRON_ML_LAYER_BILINEAR: {
            int64_t in1 = p.i(), in2 = p.i(), out = p.i();
            m = nn::Bilinear(nn::BilinearOptions(in1, in2, out).bias(p.b())).ptr();
            break;
        }
        case IRON_ML_LAYER_COSINE_SIMILARITY: {
            int64_t dim = p.i();
            m = nn::CosineSimilarity(nn::CosineSimilarityOptions().dim(dim).eps(p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_PAIRWISE_DISTANCE: {
            double norm = p.f(), eps = p.f();
            m = nn::PairwiseDistance(nn::PairwiseDistanceOptions().p(norm).eps(eps).keepdim(p.b())).ptr();
            break;
        }
        case IRON_ML_LAYER_BCE_LOSS: {
            nn::BCELossOptions o;
            o.reduction(reduction_of<nn::BCELossOptions::reduction_t>(p.i()));
            o.weight(p.t());
            m = nn::BCELoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_HUBER_LOSS: {
            nn::HuberLossOptions o;
            o.reduction(reduction_of<nn::HuberLossOptions::reduction_t>(p.i()));
            o.delta(p.f());
            m = nn::HuberLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_SMOOTH_L1_LOSS: {
            nn::SmoothL1LossOptions o;
            o.reduction(reduction_of<nn::SmoothL1LossOptions::reduction_t>(p.i()));
            if (auto beta = p.opt_f()) o.beta(*beta);
            m = nn::SmoothL1Loss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_KL_DIV_LOSS: {
            nn::KLDivLossOptions o;
            switch (p.i()) {
                case 0: o.reduction(torch::kNone); break;
                case 1: o.reduction(torch::kMean); break;
                case 2: o.reduction(torch::kSum); break;
                case 3: o.reduction(torch::kBatchMean); break;
                default: throw ArgumentError{"unknown reduction"};
            }
            o.log_target(p.b());
            m = nn::KLDivLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_CTC_LOSS: {
            nn::CTCLossOptions o;
            o.reduction(reduction_of<nn::CTCLossOptions::reduction_t>(p.i()));
            o.blank(p.i());
            o.zero_infinity(p.b());
            m = nn::CTCLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_POISSON_NLL_LOSS: {
            nn::PoissonNLLLossOptions o;
            o.reduction(reduction_of<nn::PoissonNLLLossOptions::reduction_t>(p.i()));
            o.log_input(p.b());
            o.full(p.b());
            o.eps(p.f());
            m = nn::PoissonNLLLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_COSINE_EMBEDDING_LOSS: {
            nn::CosineEmbeddingLossOptions o;
            o.reduction(reduction_of<nn::CosineEmbeddingLossOptions::reduction_t>(p.i()));
            o.margin(p.f());
            m = nn::CosineEmbeddingLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_HINGE_EMBEDDING_LOSS: {
            nn::HingeEmbeddingLossOptions o;
            o.reduction(reduction_of<nn::HingeEmbeddingLossOptions::reduction_t>(p.i()));
            o.margin(p.f());
            m = nn::HingeEmbeddingLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_MARGIN_RANKING_LOSS: {
            nn::MarginRankingLossOptions o;
            o.reduction(reduction_of<nn::MarginRankingLossOptions::reduction_t>(p.i()));
            o.margin(p.f());
            m = nn::MarginRankingLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_MULTI_MARGIN_LOSS: {
            nn::MultiMarginLossOptions o;
            o.reduction(reduction_of<nn::MultiMarginLossOptions::reduction_t>(p.i()));
            o.p(p.i());
            o.margin(p.f());
            o.weight(p.t());
            m = nn::MultiMarginLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_MULTI_LABEL_MARGIN_LOSS: {
            nn::MultiLabelMarginLossOptions o;
            o.reduction(reduction_of<nn::MultiLabelMarginLossOptions::reduction_t>(p.i()));
            m = nn::MultiLabelMarginLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_MULTI_LABEL_SOFT_MARGIN_LOSS: {
            nn::MultiLabelSoftMarginLossOptions o;
            o.reduction(reduction_of<nn::MultiLabelSoftMarginLossOptions::reduction_t>(p.i()));
            o.weight(p.t());
            m = nn::MultiLabelSoftMarginLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_SOFT_MARGIN_LOSS: {
            nn::SoftMarginLossOptions o;
            o.reduction(reduction_of<nn::SoftMarginLossOptions::reduction_t>(p.i()));
            m = nn::SoftMarginLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_TRIPLET_MARGIN_LOSS: {
            nn::TripletMarginLossOptions o;
            o.reduction(reduction_of<nn::TripletMarginLossOptions::reduction_t>(p.i()));
            o.margin(p.f());
            o.p(p.f());
            o.eps(p.f());
            o.swap(p.b());
            m = nn::TripletMarginLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_ADAPTIVE_LOG_SOFTMAX_WITH_LOSS: {
            int64_t in = p.i(), classes = p.i();
            nn::AdaptiveLogSoftmaxWithLossOptions o(in, classes, p.list());
            o.div_value(p.f());
            o.head_bias(p.b());
            m = nn::AdaptiveLogSoftmaxWithLoss(o).ptr();
            break;
        }
        case IRON_ML_LAYER_ELU: m = nn::ELU(nn::ELUOptions().alpha(p.f())).ptr(); break;
        case IRON_ML_LAYER_CELU: m = nn::CELU(nn::CELUOptions().alpha(p.f())).ptr(); break;
        case IRON_ML_LAYER_SELU: m = nn::SELU().ptr(); break;
        case IRON_ML_LAYER_SILU: m = nn::SiLU().ptr(); break;
        case IRON_ML_LAYER_FUNCTIONAL:
            m = nn::Functional([](const torch::Tensor &x) { return x; }).ptr();
            break;
        case IRON_ML_LAYER_MISH: m = nn::Mish().ptr(); break;
        case IRON_ML_LAYER_GLU: m = nn::GLU(nn::GLUOptions(p.i())).ptr(); break;
        case IRON_ML_LAYER_PRELU: {
            int64_t n = p.i();
            m = nn::PReLU(nn::PReLUOptions().num_parameters(n).init(p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_RRELU: {
            double lower = p.f();
            m = nn::RReLU(nn::RReLUOptions().lower(lower).upper(p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_RELU6: m = nn::ReLU6().ptr(); break;
        case IRON_ML_LAYER_SOFTPLUS: {
            double beta = p.f();
            m = nn::Softplus(nn::SoftplusOptions().beta(beta).threshold(p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_SOFTSIGN: m = nn::Softsign().ptr(); break;
        case IRON_ML_LAYER_SOFTMIN: m = nn::Softmin(nn::SoftminOptions(p.i())).ptr(); break;
        case IRON_ML_LAYER_SOFTMAX2D: m = nn::Softmax2d().ptr(); break;
        case IRON_ML_LAYER_SOFTSHRINK: m = nn::Softshrink(nn::SoftshrinkOptions(p.f())).ptr(); break;
        case IRON_ML_LAYER_HARDSHRINK: m = nn::Hardshrink(nn::HardshrinkOptions(p.f())).ptr(); break;
        case IRON_ML_LAYER_HARDTANH: {
            double lo = p.f();
            m = nn::Hardtanh(nn::HardtanhOptions().min_val(lo).max_val(p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_TANHSHRINK: m = nn::Tanhshrink().ptr(); break;
        case IRON_ML_LAYER_LOG_SIGMOID: m = nn::LogSigmoid().ptr(); break;
        case IRON_ML_LAYER_THRESHOLD: {
            double threshold = p.f();
            m = nn::Threshold(nn::ThresholdOptions(threshold, p.f())).ptr();
            break;
        }
        case IRON_ML_LAYER_TRIPLET_MARGIN_WITH_DISTANCE_LOSS: {
            nn::TripletMarginWithDistanceLossOptions o;
            o.reduction(reduction_of<nn::TripletMarginWithDistanceLossOptions::reduction_t>(p.i()));
            o.margin(p.f());
            o.swap(p.b());
            m = nn::TripletMarginWithDistanceLoss(o).ptr();
            break;
        }
        default: throw ArgumentError{"unknown layer kind " + std::to_string(kind)};
    }
    p.done();
    return m;
}

// One call of a layer: the method, its tensors (an absent optional one is
// undefined) and its plain arguments, read in order.
struct Call {
    int32_t method;
    std::vector<at::Tensor> in;
    const int64_t *ints;
    int64_t n_ints;
    int64_t ii = 0;

    // The layer takes lo to hi tensors, the first lo of them present.
    void expect(size_t lo, size_t hi) const {
        if (in.size() < lo || in.size() > hi)
            throw ArgumentError{"the layer takes " + std::to_string(lo) +
                                (lo == hi ? "" : " to " + std::to_string(hi)) + " tensors, got " +
                                std::to_string(in.size())};
        for (size_t k = 0; k < lo; k++)
            if (!in[k].defined())
                throw ArgumentError{"element " + std::to_string(k) + " is not a tensor"};
    }
    void forward_only() const {
        if (method != IRON_ML_CALL_FORWARD) throw ArgumentError{"the layer has no such method"};
    }
    // A forward that takes tensors only.
    void plain() const {
        forward_only();
        done();
    }
    // The optional tensor k: undefined when absent.
    at::Tensor opt(size_t k) const { return k < in.size() ? in[k] : at::Tensor(); }
    int64_t i() {
        if (ii >= n_ints) throw ArgumentError{"the call is short of integers"};
        return ints[ii++];
    }
    bool b() { return i() != 0; }
    // An optional list: a flag, then its length and its items.
    std::optional<std::vector<int64_t>> opt_list() {
        if (!b()) return std::nullopt;
        int64_t n = i();
        if (n < 0 || n > n_ints - ii) throw ArgumentError{"the call holds a bad list"};
        std::vector<int64_t> v(ints + ii, ints + ii + n);
        ii += n;
        return v;
    }
    void done() const {
        if (ii != n_ints) throw ArgumentError{"the call has too many integers"};
    }
};

using Tensors = std::vector<at::Tensor>;
using Runner = void (*)(torch::nn::Module *, Call &, Tensors &);

template <typename Impl>
Impl &as(torch::nn::Module *m) {
    return dynamic_cast<Impl &>(*m);
}

// One input, one output: every layer whose forward is Tensor -> Tensor.
template <typename Impl>
void unary(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(1, 1);
    out.push_back(as<Impl>(m).forward(c.in[0]));
}

// Two inputs, one output: the losses (input, target) and the layers of
// two inputs.
template <typename Impl>
void binary(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(2, 2);
    out.push_back(as<Impl>(m).forward(c.in[0], c.in[1]));
}

template <typename Impl>
void ternary(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(3, 3);
    out.push_back(as<Impl>(m).forward(c.in[0], c.in[1], c.in[2]));
}

// log_probs, targets, input_lengths, target_lengths. Upstream's kernel
// reads log_probs at each target label without checking the label, so one
// outside [0, classes) reads outside the tensor: it is refused here. Only
// the labels the lengths count are looked at, as upstream ignores the
// padding of a row.
void ctc_loss(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(4, 4);
    const at::Tensor &log_probs = c.in[0], &targets = c.in[1], &lengths = c.in[3];
    if (log_probs.dim() >= 1 && at::isIntegralType(targets.scalar_type(), false) &&
        at::isIntegralType(lengths.scalar_type(), false) &&
        (targets.dim() == 1 || targets.dim() == 2)) {
        int64_t classes = log_probs.size(-1);
        at::Tensor t = targets.detach().to(at::kCPU, at::kLong).contiguous();
        at::Tensor n = lengths.detach().to(at::kCPU, at::kLong).reshape({-1}).contiguous();
        const int64_t *labels = t.data_ptr<int64_t>();
        const int64_t *counts = n.data_ptr<int64_t>();
        auto check = [&](const int64_t *row, int64_t have, int64_t want) {
            for (int64_t k = 0; k < std::min(have, std::max<int64_t>(want, 0)); k++)
                if (row[k] < 0 || row[k] >= classes)
                    throw ArgumentError{"CTCLoss: the target label " + std::to_string(row[k]) +
                                        " is outside [0, " + std::to_string(classes) + ")"};
        };
        if (t.dim() == 2) {
            for (int64_t r = 0; r < std::min<int64_t>(t.size(0), n.numel()); r++)
                check(labels + r * t.size(1), t.size(1), counts[r]);
        } else {
            int64_t at_label = 0;
            for (int64_t r = 0; r < n.numel() && at_label < t.numel(); r++) {
                check(labels + at_label, t.numel() - at_label, counts[r]);
                at_label += std::max<int64_t>(counts[r], 0);
            }
        }
    }
    out.push_back(as<torch::nn::CTCLossImpl>(m).forward(c.in[0], c.in[1], c.in[2], c.in[3]));
}

// A pooling layer that can return the indices of its maxima: forward, or
// forward_with_indices (output, indices).
template <typename Impl>
void pooled(torch::nn::Module *m, Call &c, Tensors &out) {
    c.expect(1, 1);
    c.done();
    if (c.method == IRON_ML_CALL_FORWARD) {
        out.push_back(as<Impl>(m).forward(c.in[0]));
    } else if (c.method == IRON_ML_CALL_FORWARD_WITH_INDICES) {
        auto r = as<Impl>(m).forward_with_indices(c.in[0]);
        out.push_back(std::get<0>(r));
        out.push_back(std::get<1>(r));
    } else {
        throw ArgumentError{"the layer has no such method"};
    }
}

// input, or input, h0, c0: output, h_n, c_n.
void lstm(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(1, 3);
    if (c.in.size() == 2 || (c.in.size() == 3 && c.in[1].defined() != c.in[2].defined()))
        throw ArgumentError{"LSTM takes the input, or the input, h0 and c0"};
    auto &l = as<torch::nn::LSTMImpl>(m);
    auto r = c.opt(1).defined() ? l.forward(c.in[0], std::make_tuple(c.in[1], c.in[2]))
                                : l.forward(c.in[0]);
    out.push_back(std::get<0>(r));
    out.push_back(std::get<0>(std::get<1>(r)));
    out.push_back(std::get<1>(std::get<1>(r)));
}

// input, or input, h0: output, h_n (GRU, RNN).
template <typename Impl>
void recurrent(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(1, 2);
    auto r = as<Impl>(m).forward(c.in[0], c.opt(1));
    out.push_back(std::get<0>(r));
    out.push_back(std::get<1>(r));
}

// input, or input, h: the next h (RNNCell, GRUCell).
template <typename Impl>
void cell(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(1, 2);
    out.push_back(as<Impl>(m).forward(c.in[0], c.opt(1)));
}

// input, or input, h, c: the next h and c.
void lstm_cell(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(1, 3);
    if (c.opt(1).defined() != c.opt(2).defined())
        throw ArgumentError{"LSTMCell takes the input, or the input, h and c"};
    auto &l = as<torch::nn::LSTMCellImpl>(m);
    auto r = c.opt(1).defined()
                 ? l.forward(c.in[0], std::make_optional(std::make_tuple(c.in[1], c.in[2])))
                 : l.forward(c.in[0]);
    out.push_back(std::get<0>(r));
    out.push_back(std::get<1>(r));
}

// query, key, value, key_padding_mask?, attn_mask?; need_weights,
// average_attn_weights: the output, and the weights when asked for.
void multihead_attention(torch::nn::Module *m, Call &c, Tensors &out) {
    c.forward_only();
    c.expect(3, 5);
    bool need_weights = c.b(), average = c.b();
    c.done();
    auto r = as<torch::nn::MultiheadAttentionImpl>(m).forward(c.in[0], c.in[1], c.in[2], c.opt(3),
                                                              need_weights, c.opt(4), average);
    out.push_back(std::get<0>(r));
    if (std::get<1>(r).defined()) out.push_back(std::get<1>(r));
}

// src, src_mask?, src_key_padding_mask? (an encoder layer or an encoder).
template <typename Impl>
void encoder(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(1, 3);
    out.push_back(as<Impl>(m).forward(c.in[0], c.opt(1), c.opt(2)));
}

// tgt, memory, tgt_mask?, memory_mask?, tgt_key_padding_mask?,
// memory_key_padding_mask? (a decoder layer or a decoder).
template <typename Impl>
void decoder(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(2, 6);
    out.push_back(as<Impl>(m).forward(c.in[0], c.in[1], c.opt(2), c.opt(3), c.opt(4), c.opt(5)));
}

// src, tgt, src_mask?, tgt_mask?, memory_mask?, src_key_padding_mask?,
// tgt_key_padding_mask?, memory_key_padding_mask?.
void transformer(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(2, 8);
    out.push_back(as<torch::nn::TransformerImpl>(m).forward(c.in[0], c.in[1], c.opt(2), c.opt(3),
                                                            c.opt(4), c.opt(5), c.opt(6), c.opt(7)));
}

// input; output_size (optional).
template <typename Impl>
void conv_transpose(torch::nn::Module *m, Call &c, Tensors &out) {
    c.forward_only();
    c.expect(1, 1);
    std::optional<std::vector<int64_t>> size;
    if (c.n_ints > 0) size = c.opt_list();
    c.done();
    out.push_back(size ? as<Impl>(m).forward(c.in[0], at::IntArrayRef(*size))
                       : as<Impl>(m).forward(c.in[0]));
}

// input, indices; output_size (optional).
template <typename Impl>
void max_unpool(torch::nn::Module *m, Call &c, Tensors &out) {
    c.forward_only();
    c.expect(2, 2);
    std::optional<std::vector<int64_t>> size;
    if (c.n_ints > 0) size = c.opt_list();
    c.done();
    out.push_back(as<Impl>(m).forward(c.in[0], c.in[1], size));
}

// input, offsets?, per_sample_weights?.
void embedding_bag(torch::nn::Module *m, Call &c, Tensors &out) {
    c.plain();
    c.expect(1, 3);
    out.push_back(as<torch::nn::EmbeddingBagImpl>(m).forward(c.in[0], c.opt(1), c.opt(2)));
}

// forward(input, target): output, loss; log_prob(input); predict(input).
void adaptive_softmax(torch::nn::Module *m, Call &c, Tensors &out) {
    auto &l = as<torch::nn::AdaptiveLogSoftmaxWithLossImpl>(m);
    c.done();
    switch (c.method) {
        case IRON_ML_CALL_FORWARD: {
            c.expect(2, 2);
            auto r = l.forward(c.in[0], c.in[1]);
            out.push_back(r.output);
            out.push_back(at::scalar_tensor(r.loss, at::TensorOptions().dtype(at::kDouble)));
            break;
        }
        case IRON_ML_CALL_LOG_PROB:
            c.expect(1, 1);
            out.push_back(l.log_prob(c.in[0]));
            break;
        case IRON_ML_CALL_PREDICT:
            c.expect(1, 1);
            out.push_back(l.predict(c.in[0]));
            break;
        default: throw ArgumentError{"the layer has no such method"};
    }
}

// The forward of each built-in layer by its class. A handle made by
// named_children is the same object, so the class is the key, not the
// kind it was made from.
const std::unordered_map<std::type_index, Runner> &runners() {
    namespace nn = torch::nn;
    static const std::unordered_map<std::type_index, Runner> table = {
        {typeid(nn::LinearImpl), &unary<nn::LinearImpl>},
        {typeid(nn::Conv1dImpl), &unary<nn::Conv1dImpl>},
        {typeid(nn::Conv2dImpl), &unary<nn::Conv2dImpl>},
        {typeid(nn::Conv3dImpl), &unary<nn::Conv3dImpl>},
        {typeid(nn::BatchNorm1dImpl), &unary<nn::BatchNorm1dImpl>},
        {typeid(nn::BatchNorm2dImpl), &unary<nn::BatchNorm2dImpl>},
        {typeid(nn::BatchNorm3dImpl), &unary<nn::BatchNorm3dImpl>},
        {typeid(nn::LayerNormImpl), &unary<nn::LayerNormImpl>},
        {typeid(nn::GroupNormImpl), &unary<nn::GroupNormImpl>},
        {typeid(nn::DropoutImpl), &unary<nn::DropoutImpl>},
        {typeid(nn::Dropout2dImpl), &unary<nn::Dropout2dImpl>},
        {typeid(nn::EmbeddingImpl), &unary<nn::EmbeddingImpl>},
        {typeid(nn::ReLUImpl), &unary<nn::ReLUImpl>},
        {typeid(nn::LeakyReLUImpl), &unary<nn::LeakyReLUImpl>},
        {typeid(nn::GELUImpl), &unary<nn::GELUImpl>},
        {typeid(nn::TanhImpl), &unary<nn::TanhImpl>},
        {typeid(nn::SigmoidImpl), &unary<nn::SigmoidImpl>},
        {typeid(nn::SoftmaxImpl), &unary<nn::SoftmaxImpl>},
        {typeid(nn::LogSoftmaxImpl), &unary<nn::LogSoftmaxImpl>},
        {typeid(nn::IdentityImpl), &unary<nn::IdentityImpl>},
        {typeid(nn::FlattenImpl), &unary<nn::FlattenImpl>},
        {typeid(nn::MaxPool2dImpl), &pooled<nn::MaxPool2dImpl>},
        {typeid(nn::AvgPool2dImpl), &unary<nn::AvgPool2dImpl>},
        {typeid(nn::LSTMImpl), &lstm},
        {typeid(nn::GRUImpl), &recurrent<nn::GRUImpl>},
        {typeid(nn::MSELossImpl), &binary<nn::MSELossImpl>},
        {typeid(nn::L1LossImpl), &binary<nn::L1LossImpl>},
        {typeid(nn::CrossEntropyLossImpl), &binary<nn::CrossEntropyLossImpl>},
        {typeid(nn::NLLLossImpl), &binary<nn::NLLLossImpl>},
        {typeid(nn::BCEWithLogitsLossImpl), &binary<nn::BCEWithLogitsLossImpl>},
        {typeid(nn::MultiheadAttentionImpl), &multihead_attention},
        {typeid(nn::TransformerEncoderLayerImpl), &encoder<nn::TransformerEncoderLayerImpl>},
        {typeid(nn::TransformerDecoderLayerImpl), &decoder<nn::TransformerDecoderLayerImpl>},
        {typeid(nn::TransformerEncoderImpl), &encoder<nn::TransformerEncoderImpl>},
        {typeid(nn::TransformerDecoderImpl), &decoder<nn::TransformerDecoderImpl>},
        {typeid(nn::TransformerImpl), &transformer},
        {typeid(nn::RNNImpl), &recurrent<nn::RNNImpl>},
        {typeid(nn::RNNCellImpl), &cell<nn::RNNCellImpl>},
        {typeid(nn::LSTMCellImpl), &lstm_cell},
        {typeid(nn::GRUCellImpl), &cell<nn::GRUCellImpl>},
        {typeid(nn::ConvTranspose1dImpl), &conv_transpose<nn::ConvTranspose1dImpl>},
        {typeid(nn::ConvTranspose2dImpl), &conv_transpose<nn::ConvTranspose2dImpl>},
        {typeid(nn::ConvTranspose3dImpl), &conv_transpose<nn::ConvTranspose3dImpl>},
        {typeid(nn::FoldImpl), &unary<nn::FoldImpl>},
        {typeid(nn::UnfoldImpl), &unary<nn::UnfoldImpl>},
        {typeid(nn::UpsampleImpl), &unary<nn::UpsampleImpl>},
        {typeid(nn::PixelShuffleImpl), &unary<nn::PixelShuffleImpl>},
        {typeid(nn::PixelUnshuffleImpl), &unary<nn::PixelUnshuffleImpl>},
        {typeid(nn::UnflattenImpl), &unary<nn::UnflattenImpl>},
        {typeid(nn::AdaptiveAvgPool1dImpl), &unary<nn::AdaptiveAvgPool1dImpl>},
        {typeid(nn::AdaptiveAvgPool2dImpl), &unary<nn::AdaptiveAvgPool2dImpl>},
        {typeid(nn::AdaptiveAvgPool3dImpl), &unary<nn::AdaptiveAvgPool3dImpl>},
        {typeid(nn::AdaptiveMaxPool1dImpl), &pooled<nn::AdaptiveMaxPool1dImpl>},
        {typeid(nn::AdaptiveMaxPool2dImpl), &pooled<nn::AdaptiveMaxPool2dImpl>},
        {typeid(nn::AdaptiveMaxPool3dImpl), &pooled<nn::AdaptiveMaxPool3dImpl>},
        {typeid(nn::AvgPool1dImpl), &unary<nn::AvgPool1dImpl>},
        {typeid(nn::AvgPool3dImpl), &unary<nn::AvgPool3dImpl>},
        {typeid(nn::MaxPool1dImpl), &pooled<nn::MaxPool1dImpl>},
        {typeid(nn::MaxPool3dImpl), &pooled<nn::MaxPool3dImpl>},
        {typeid(nn::MaxUnpool1dImpl), &max_unpool<nn::MaxUnpool1dImpl>},
        {typeid(nn::MaxUnpool2dImpl), &max_unpool<nn::MaxUnpool2dImpl>},
        {typeid(nn::MaxUnpool3dImpl), &max_unpool<nn::MaxUnpool3dImpl>},
        {typeid(nn::LPPool1dImpl), &unary<nn::LPPool1dImpl>},
        {typeid(nn::LPPool2dImpl), &unary<nn::LPPool2dImpl>},
        {typeid(nn::LPPool3dImpl), &unary<nn::LPPool3dImpl>},
        {typeid(nn::FractionalMaxPool2dImpl), &pooled<nn::FractionalMaxPool2dImpl>},
        {typeid(nn::FractionalMaxPool3dImpl), &pooled<nn::FractionalMaxPool3dImpl>},
        {typeid(nn::ReflectionPad1dImpl), &unary<nn::ReflectionPad1dImpl>},
        {typeid(nn::ReflectionPad2dImpl), &unary<nn::ReflectionPad2dImpl>},
        {typeid(nn::ReflectionPad3dImpl), &unary<nn::ReflectionPad3dImpl>},
        {typeid(nn::ReplicationPad1dImpl), &unary<nn::ReplicationPad1dImpl>},
        {typeid(nn::ReplicationPad2dImpl), &unary<nn::ReplicationPad2dImpl>},
        {typeid(nn::ReplicationPad3dImpl), &unary<nn::ReplicationPad3dImpl>},
        {typeid(nn::ZeroPad1dImpl), &unary<nn::ZeroPad1dImpl>},
        {typeid(nn::ZeroPad2dImpl), &unary<nn::ZeroPad2dImpl>},
        {typeid(nn::ZeroPad3dImpl), &unary<nn::ZeroPad3dImpl>},
        {typeid(nn::ConstantPad1dImpl), &unary<nn::ConstantPad1dImpl>},
        {typeid(nn::ConstantPad2dImpl), &unary<nn::ConstantPad2dImpl>},
        {typeid(nn::ConstantPad3dImpl), &unary<nn::ConstantPad3dImpl>},
        {typeid(nn::InstanceNorm1dImpl), &unary<nn::InstanceNorm1dImpl>},
        {typeid(nn::InstanceNorm2dImpl), &unary<nn::InstanceNorm2dImpl>},
        {typeid(nn::InstanceNorm3dImpl), &unary<nn::InstanceNorm3dImpl>},
        {typeid(nn::LocalResponseNormImpl), &unary<nn::LocalResponseNormImpl>},
        {typeid(nn::CrossMapLRN2dImpl), &unary<nn::CrossMapLRN2dImpl>},
        {typeid(nn::AlphaDropoutImpl), &unary<nn::AlphaDropoutImpl>},
        {typeid(nn::FeatureAlphaDropoutImpl), &unary<nn::FeatureAlphaDropoutImpl>},
        {typeid(nn::Dropout3dImpl), &unary<nn::Dropout3dImpl>},
        {typeid(nn::EmbeddingBagImpl), &embedding_bag},
        {typeid(nn::BilinearImpl), &binary<nn::BilinearImpl>},
        {typeid(nn::CosineSimilarityImpl), &binary<nn::CosineSimilarityImpl>},
        {typeid(nn::PairwiseDistanceImpl), &binary<nn::PairwiseDistanceImpl>},
        {typeid(nn::BCELossImpl), &binary<nn::BCELossImpl>},
        {typeid(nn::HuberLossImpl), &binary<nn::HuberLossImpl>},
        {typeid(nn::SmoothL1LossImpl), &binary<nn::SmoothL1LossImpl>},
        {typeid(nn::KLDivLossImpl), &binary<nn::KLDivLossImpl>},
        {typeid(nn::CTCLossImpl), &ctc_loss},
        {typeid(nn::PoissonNLLLossImpl), &binary<nn::PoissonNLLLossImpl>},
        {typeid(nn::CosineEmbeddingLossImpl), &ternary<nn::CosineEmbeddingLossImpl>},
        {typeid(nn::HingeEmbeddingLossImpl), &binary<nn::HingeEmbeddingLossImpl>},
        {typeid(nn::MarginRankingLossImpl), &ternary<nn::MarginRankingLossImpl>},
        {typeid(nn::MultiMarginLossImpl), &binary<nn::MultiMarginLossImpl>},
        {typeid(nn::MultiLabelMarginLossImpl), &binary<nn::MultiLabelMarginLossImpl>},
        {typeid(nn::MultiLabelSoftMarginLossImpl), &binary<nn::MultiLabelSoftMarginLossImpl>},
        {typeid(nn::SoftMarginLossImpl), &binary<nn::SoftMarginLossImpl>},
        {typeid(nn::TripletMarginLossImpl), &ternary<nn::TripletMarginLossImpl>},
        {typeid(nn::AdaptiveLogSoftmaxWithLossImpl), &adaptive_softmax},
        {typeid(nn::ELUImpl), &unary<nn::ELUImpl>},
        {typeid(nn::CELUImpl), &unary<nn::CELUImpl>},
        {typeid(nn::SELUImpl), &unary<nn::SELUImpl>},
        {typeid(nn::SiLUImpl), &unary<nn::SiLUImpl>},
        {typeid(nn::MishImpl), &unary<nn::MishImpl>},
        {typeid(nn::GLUImpl), &unary<nn::GLUImpl>},
        {typeid(nn::PReLUImpl), &unary<nn::PReLUImpl>},
        {typeid(nn::RReLUImpl), &unary<nn::RReLUImpl>},
        {typeid(nn::ReLU6Impl), &unary<nn::ReLU6Impl>},
        {typeid(nn::SoftplusImpl), &unary<nn::SoftplusImpl>},
        {typeid(nn::SoftsignImpl), &unary<nn::SoftsignImpl>},
        {typeid(nn::SoftminImpl), &unary<nn::SoftminImpl>},
        {typeid(nn::Softmax2dImpl), &unary<nn::Softmax2dImpl>},
        {typeid(nn::SoftshrinkImpl), &unary<nn::SoftshrinkImpl>},
        {typeid(nn::HardshrinkImpl), &unary<nn::HardshrinkImpl>},
        {typeid(nn::HardtanhImpl), &unary<nn::HardtanhImpl>},
        {typeid(nn::TanhshrinkImpl), &unary<nn::TanhshrinkImpl>},
        {typeid(nn::LogSigmoidImpl), &unary<nn::LogSigmoidImpl>},
        {typeid(nn::ThresholdImpl), &unary<nn::ThresholdImpl>},
        {typeid(nn::TripletMarginWithDistanceLossImpl), &ternary<nn::TripletMarginWithDistanceLossImpl>},
    };
    return table;
}

Tensors run_layer(torch::nn::Module *m, Call &c) {
    Tensors out;
    auto &table = runners();
    auto it = table.find(std::type_index(typeid(*m)));
    if (it == table.end())
        throw ArgumentError{"the module '" + m->name() + "' has no built-in forward"};
    it->second(m, c, out);
    return out;
}

// The methods that need no layer.
Tensors run_static(Call &c) {
    Tensors out;
    switch (c.method) {
        case IRON_ML_CALL_SQUARE_SUBSEQUENT_MASK: {
            c.expect(0, 0);
            int64_t size = c.i();
            c.done();
            if (size < 0) throw ArgumentError{"the size of a mask is not negative"};
            out.push_back(torch::nn::TransformerImpl::generate_square_subsequent_mask(size));
            break;
        }
        default: throw ArgumentError{"the method needs a layer"};
    }
    return out;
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
        Call c{IRON_ML_CALL_FORWARD, tensor_list(inputs, n), nullptr, 0};
        return run_layer(m->module.get(), c);
    });
}

IronMlStatus iron_ml_layer_call(IronMlModule *m, int32_t method, IronMlTensor *const *inputs,
                                int64_t n, const int64_t *ints, int64_t n_ints,
                                IronMlTensor ***out, int64_t *count, char **message) {
    return produce_list(out, count, message, [&] {
        check_buffer(inputs, n);
        check_buffer(ints, n_ints);
        Call c{method, {}, ints, n_ints};
        c.in.reserve(static_cast<size_t>(n));
        for (int64_t k = 0; k < n; k++)
            c.in.push_back(inputs[k] ? inputs[k]->tensor : at::Tensor());
        if (!m) return run_static(c);
        if (!m->module) throw ArgumentError{"the module is not a module"};
        return run_layer(m->module.get(), c);
    });
}

}  // extern "C"
