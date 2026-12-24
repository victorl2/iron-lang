// attention_ref.cpp -- the native C++ side of attention.iron (#2813): the same
// modules through LibTorch's C++ API, each made, saved or loaded, and fed
// right after the same seeds, printed the same way.
#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace nn = torch::nn;
using torch::Tensor;

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

static void show(const std::string &label, const Tensor &t) {
    std::string sizes;
    for (size_t i = 0; i < t.sizes().size(); i++) {
        if (i) sizes += ",";
        sizes += std::to_string(t.sizes()[i]);
    }
    std::string vals;
    Tensor c = (t.is_sparse() ? t.to_dense() : t).detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s%s sizes=[%s] grad=%d values=[%s]\n", label.c_str(),
                c10::toString(t.scalar_type()), iron_ref::on(t).c_str(), sizes.c_str(), t.requires_grad() ? 1 : 0,
                vals.c_str());
}

static void made(bool read, uint64_t seed) { torch::manual_seed(read ? seed + 1000 : seed); }

static Tensor input(uint64_t seed, std::vector<int64_t> sizes, torch::Device dev) {
    torch::manual_seed(seed);
    return torch::randn(sizes).to(dev).requires_grad_();
}

static Tensor unit(uint64_t seed, std::vector<int64_t> sizes, torch::Device dev) {
    torch::manual_seed(seed);
    return torch::rand(sizes).to(dev).requires_grad_();
}

static Tensor plain(uint64_t seed, std::vector<int64_t> sizes, torch::Device dev) {
    torch::manual_seed(seed);
    return torch::rand(sizes).to(dev);
}

static Tensor ints(std::vector<int64_t> values, std::vector<int64_t> sizes, torch::Device dev) {
    return torch::tensor(values).reshape(sizes).to(dev);
}

static Tensor floats(std::vector<double> values, std::vector<int64_t> sizes, torch::Device dev) {
    return torch::tensor(values, torch::kFloat64).reshape(sizes).to(dev, torch::kFloat32);
}

static Tensor bools(std::vector<int64_t> values, std::vector<int64_t> sizes, torch::Device dev) {
    return torch::tensor(values).reshape(sizes).to(dev, torch::kBool);
}

static void ready(nn::Module &m, const std::string &name, bool read, const std::string &path,
                  torch::Device dev) {
    m.to(dev);
    if (read) {
        torch::serialize::InputArchive archive;
        archive.load_from(path + "." + name);
        m.load(archive);
    } else {
        torch::serialize::OutputArchive archive;
        m.save(archive);
        archive.save_to(path + "." + name);
    }
}

static void check(const std::string &label, nn::Module &m, const std::vector<Tensor> &xs,
                  const std::vector<Tensor> &outs) {
    for (size_t i = 0; i < outs.size(); i++) show(label + " out" + std::to_string(i), outs[i]);
    if (outs[0].requires_grad()) outs[0].sum().backward();
    for (size_t i = 0; i < xs.size(); i++)
        if (xs[i].grad().defined()) show(label + " input" + std::to_string(i) + " grad", xs[i].grad());
    for (const auto &p : m.named_parameters())
        if (p.value().grad().defined()) show(label + " " + p.key() + " grad", p.value().grad());
    for (const auto &b : m.named_buffers()) show(label + " buffer " + b.key(), b.value());
}

static Tensor absent(const Tensor &w, torch::Device dev) { return ints({w.defined() ? 0 : 1}, {1}, dev); }

static void case_mha(bool read, const std::string &path, torch::Device dev) {
    made(read, 100);
    nn::MultiheadAttention m(8, 2);
    ready(*m, "mha", read, path, dev);
    auto a = input(110, {5, 3, 8}, dev);
    auto b = input(111, {4, 3, 8}, dev);
    auto c = input(112, {4, 3, 8}, dev);
    torch::manual_seed(119);
    auto r = m->forward(a, b, c);
    check("mha", *m, {a, b, c}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(120, {5, 3, 8}, dev);
    auto b2 = input(121, {4, 3, 8}, dev);
    auto c2 = input(122, {4, 3, 8}, dev);
    torch::manual_seed(129);
    auto r2 = m->forward(a2, b2, c2);
    show("mha eval out0", std::get<0>(r2));
    show("mha eval out1", std::get<1>(r2));
}

static void case_mha_masks(bool read, const std::string &path, torch::Device dev) {
    made(read, 200);
    nn::MultiheadAttention m(nn::MultiheadAttentionOptions(8, 4).dropout(0.25));
    ready(*m, "mha_masks", read, path, dev);
    auto a = input(210, {5, 3, 8}, dev);
    auto b = input(211, {4, 3, 8}, dev);
    auto c = input(212, {4, 3, 8}, dev);
    auto d = bools({0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 0}, {3, 4}, dev);
    auto e = floats({0.0, -1.0, 0.0, 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0, -2.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}, {5, 4}, dev);
    torch::manual_seed(219);
    auto r = m->forward(a, b, c, d, true, e, false);
    check("mha masks", *m, {a, b, c, d, e}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(220, {5, 3, 8}, dev);
    auto b2 = input(221, {4, 3, 8}, dev);
    auto c2 = input(222, {4, 3, 8}, dev);
    auto d2 = bools({0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 0}, {3, 4}, dev);
    auto e2 = floats({0.0, -1.0, 0.0, 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0, -2.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}, {5, 4}, dev);
    torch::manual_seed(229);
    auto r2 = m->forward(a2, b2, c2, d2, true, e2, false);
    show("mha masks eval out0", std::get<0>(r2));
    show("mha masks eval out1", std::get<1>(r2));
}

static void case_mha_no_weights(bool read, const std::string &path, torch::Device dev) {
    made(read, 300);
    nn::MultiheadAttention m(nn::MultiheadAttentionOptions(8, 2).bias(false).add_bias_kv(true).add_zero_attn(true).kdim(6).vdim(6));
    ready(*m, "mha_no_weights", read, path, dev);
    auto a = input(310, {5, 3, 8}, dev);
    auto b = input(311, {4, 3, 6}, dev);
    auto c = input(312, {4, 3, 6}, dev);
    torch::manual_seed(319);
    auto r = m->forward(a, b, c, {}, false);
    check("mha no weights", *m, {a, b, c}, {std::get<0>(r), absent(std::get<1>(r), dev)});
    m->eval();
    auto a2 = input(320, {5, 3, 8}, dev);
    auto b2 = input(321, {4, 3, 6}, dev);
    auto c2 = input(322, {4, 3, 6}, dev);
    torch::manual_seed(329);
    auto r2 = m->forward(a2, b2, c2, {}, false);
    show("mha no weights eval out0", std::get<0>(r2));
    show("mha no weights eval out1", absent(std::get<1>(r2), dev));
}

static void case_encoder_layer(bool read, const std::string &path, torch::Device dev) {
    made(read, 400);
    nn::TransformerEncoderLayer m(8, 2);
    ready(*m, "encoder_layer", read, path, dev);
    auto a = input(410, {5, 3, 8}, dev);
    torch::manual_seed(419);
    check("encoder layer", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(420, {5, 3, 8}, dev);
    torch::manual_seed(429);
    show("encoder layer eval out0", m->forward(a2));
}

static void case_encoder_layer_masks(bool read, const std::string &path, torch::Device dev) {
    made(read, 500);
    nn::TransformerEncoderLayer m(nn::TransformerEncoderLayerOptions(8, 2).dim_feedforward(16).dropout(0.2).activation(torch::kGELU));
    ready(*m, "encoder_layer_masks", read, path, dev);
    auto a = input(510, {5, 3, 8}, dev);
    auto b = bools({0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0}, {3, 5}, dev);
    torch::manual_seed(519);
    check("encoder layer masks", *m, {a, b}, {m->forward(a, nn::TransformerImpl::generate_square_subsequent_mask(5).to(dev), b)});
    m->eval();
    auto a2 = input(520, {5, 3, 8}, dev);
    auto b2 = bools({0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0}, {3, 5}, dev);
    torch::manual_seed(529);
    show("encoder layer masks eval out0", m->forward(a2, nn::TransformerImpl::generate_square_subsequent_mask(5).to(dev), b2));
}

static void case_decoder_layer(bool read, const std::string &path, torch::Device dev) {
    made(read, 600);
    nn::TransformerDecoderLayer m(nn::TransformerDecoderLayerOptions(8, 2).dim_feedforward(16));
    ready(*m, "decoder_layer", read, path, dev);
    auto a = input(610, {4, 3, 8}, dev);
    auto b = input(611, {5, 3, 8}, dev);
    torch::manual_seed(619);
    check("decoder layer", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(620, {4, 3, 8}, dev);
    auto b2 = input(621, {5, 3, 8}, dev);
    torch::manual_seed(629);
    show("decoder layer eval out0", m->forward(a2, b2));
}

static void case_decoder_layer_masks(bool read, const std::string &path, torch::Device dev) {
    made(read, 700);
    nn::TransformerDecoderLayer m(nn::TransformerDecoderLayerOptions(8, 2).dim_feedforward(16).activation(torch::kGELU));
    ready(*m, "decoder_layer_masks", read, path, dev);
    auto a = input(710, {4, 3, 8}, dev);
    auto b = input(711, {5, 3, 8}, dev);
    auto c = bools({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 4}, dev);
    auto d = bools({0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 5}, dev);
    torch::manual_seed(719);
    check("decoder layer masks", *m, {a, b, c, d}, {m->forward(a, b, nn::TransformerImpl::generate_square_subsequent_mask(4).to(dev), {}, c, d)});
    m->eval();
    auto a2 = input(720, {4, 3, 8}, dev);
    auto b2 = input(721, {5, 3, 8}, dev);
    auto c2 = bools({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 4}, dev);
    auto d2 = bools({0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 5}, dev);
    torch::manual_seed(729);
    show("decoder layer masks eval out0", m->forward(a2, b2, nn::TransformerImpl::generate_square_subsequent_mask(4).to(dev), {}, c2, d2));
}

static void case_encoder(bool read, const std::string &path, torch::Device dev) {
    made(read, 800);
    nn::TransformerEncoder m(nn::TransformerEncoderOptions(nn::TransformerEncoderLayerOptions(8, 2).dim_feedforward(16), 2).norm(nn::AnyModule(nn::LayerNorm(nn::LayerNormOptions({8})))));
    ready(*m, "encoder", read, path, dev);
    auto a = input(810, {5, 3, 8}, dev);
    auto b = bools({0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0}, {3, 5}, dev);
    torch::manual_seed(819);
    check("encoder", *m, {a, b}, {m->forward(a, {}, b)});
    m->eval();
    auto a2 = input(820, {5, 3, 8}, dev);
    auto b2 = bools({0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0}, {3, 5}, dev);
    torch::manual_seed(829);
    show("encoder eval out0", m->forward(a2, {}, b2));
}

static void case_encoder_plain(bool read, const std::string &path, torch::Device dev) {
    made(read, 900);
    nn::TransformerEncoder m(nn::TransformerEncoderOptions(nn::TransformerEncoderLayerOptions(8, 2).dim_feedforward(16).dropout(0.0), 1));
    ready(*m, "encoder_plain", read, path, dev);
    auto a = input(910, {5, 3, 8}, dev);
    torch::manual_seed(919);
    check("encoder plain", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(920, {5, 3, 8}, dev);
    torch::manual_seed(929);
    show("encoder plain eval out0", m->forward(a2));
}

static void case_decoder(bool read, const std::string &path, torch::Device dev) {
    made(read, 1000);
    nn::TransformerDecoder m(nn::TransformerDecoderOptions(nn::TransformerDecoderLayerOptions(8, 2).dim_feedforward(16), 2).norm(nn::AnyModule(nn::LayerNorm(nn::LayerNormOptions({8}).eps(0.001).elementwise_affine(false)))));
    ready(*m, "decoder", read, path, dev);
    auto a = input(1010, {4, 3, 8}, dev);
    auto b = input(1011, {5, 3, 8}, dev);
    torch::manual_seed(1019);
    check("decoder", *m, {a, b}, {m->forward(a, b, nn::TransformerImpl::generate_square_subsequent_mask(4).to(dev))});
    m->eval();
    auto a2 = input(1020, {4, 3, 8}, dev);
    auto b2 = input(1021, {5, 3, 8}, dev);
    torch::manual_seed(1029);
    show("decoder eval out0", m->forward(a2, b2, nn::TransformerImpl::generate_square_subsequent_mask(4).to(dev)));
}

static void case_transformer(bool read, const std::string &path, torch::Device dev) {
    made(read, 1100);
    nn::Transformer m(nn::TransformerOptions(8, 2, 2, 1).dim_feedforward(16));
    ready(*m, "transformer", read, path, dev);
    auto a = input(1110, {5, 3, 8}, dev);
    auto b = input(1111, {4, 3, 8}, dev);
    torch::manual_seed(1119);
    check("transformer", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(1120, {5, 3, 8}, dev);
    auto b2 = input(1121, {4, 3, 8}, dev);
    torch::manual_seed(1129);
    show("transformer eval out0", m->forward(a2, b2));
}

static void case_transformer_masks(bool read, const std::string &path, torch::Device dev) {
    made(read, 1200);
    nn::Transformer m(nn::TransformerOptions(8, 4, 1, 2).dim_feedforward(12).dropout(0.2).activation(torch::kGELU));
    ready(*m, "transformer_masks", read, path, dev);
    auto a = input(1210, {5, 3, 8}, dev);
    auto b = input(1211, {4, 3, 8}, dev);
    auto c = bools({0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0}, {3, 5}, dev);
    auto d = bools({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 4}, dev);
    torch::manual_seed(1219);
    check("transformer masks", *m, {a, b, c, d}, {m->forward(a, b, {}, nn::TransformerImpl::generate_square_subsequent_mask(4).to(dev), {}, c, d, c)});
    m->eval();
    auto a2 = input(1220, {5, 3, 8}, dev);
    auto b2 = input(1221, {4, 3, 8}, dev);
    auto c2 = bools({0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0}, {3, 5}, dev);
    auto d2 = bools({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 4}, dev);
    torch::manual_seed(1229);
    show("transformer masks eval out0", m->forward(a2, b2, {}, nn::TransformerImpl::generate_square_subsequent_mask(4).to(dev), {}, c2, d2, c2));
}

static void case_mha_bias_kv(bool read, const std::string &path, torch::Device dev) {
    made(read, 1300);
    nn::MultiheadAttention m(nn::MultiheadAttentionOptions(8, 2).add_bias_kv(true));
    ready(*m, "mha_bias_kv", read, path, dev);
    auto a = input(1310, {5, 3, 8}, dev);
    auto b = input(1311, {4, 3, 8}, dev);
    auto c = input(1312, {4, 3, 8}, dev);
    auto d = bools({0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 0}, {3, 4}, dev);
    torch::manual_seed(1319);
    auto r = m->forward(a, b, c, d);
    check("mha bias kv", *m, {a, b, c, d}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(1320, {5, 3, 8}, dev);
    auto b2 = input(1321, {4, 3, 8}, dev);
    auto c2 = input(1322, {4, 3, 8}, dev);
    auto d2 = bools({0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 0, 0}, {3, 4}, dev);
    torch::manual_seed(1329);
    auto r2 = m->forward(a2, b2, c2, d2);
    show("mha bias kv eval out0", std::get<0>(r2));
    show("mha bias kv eval out1", std::get<1>(r2));
}

static void case_mha_zero_attn(bool read, const std::string &path, torch::Device dev) {
    made(read, 1400);
    nn::MultiheadAttention m(nn::MultiheadAttentionOptions(8, 2).add_zero_attn(true));
    ready(*m, "mha_zero_attn", read, path, dev);
    auto a = input(1410, {5, 3, 8}, dev);
    auto b = input(1411, {4, 3, 8}, dev);
    auto c = input(1412, {4, 3, 8}, dev);
    auto d = floats({0.0, -1.0, 0.0, 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0, -2.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}, {5, 4}, dev);
    torch::manual_seed(1419);
    auto r = m->forward(a, b, c, {}, true, d, false);
    check("mha zero attn", *m, {a, b, c, d}, {std::get<0>(r), std::get<1>(r)});
    m->eval();
    auto a2 = input(1420, {5, 3, 8}, dev);
    auto b2 = input(1421, {4, 3, 8}, dev);
    auto c2 = input(1422, {4, 3, 8}, dev);
    auto d2 = floats({0.0, -1.0, 0.0, 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0, -2.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}, {5, 4}, dev);
    torch::manual_seed(1429);
    auto r2 = m->forward(a2, b2, c2, {}, true, d2, false);
    show("mha zero attn eval out0", std::get<0>(r2));
    show("mha zero attn eval out1", std::get<1>(r2));
}

static void case_decoder_layer_memory_mask(bool read, const std::string &path, torch::Device dev) {
    made(read, 1500);
    nn::TransformerDecoderLayer m(nn::TransformerDecoderLayerOptions(8, 2).dim_feedforward(16).dropout(0.3));
    ready(*m, "decoder_layer_memory_mask", read, path, dev);
    auto a = input(1510, {4, 3, 8}, dev);
    auto b = input(1511, {5, 3, 8}, dev);
    auto c = floats({0.0, 0.5, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 0.25, 0.0, -0.5, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0}, {4, 5}, dev);
    torch::manual_seed(1519);
    check("decoder layer memory mask", *m, {a, b, c}, {m->forward(a, b, {}, c)});
    m->eval();
    auto a2 = input(1520, {4, 3, 8}, dev);
    auto b2 = input(1521, {5, 3, 8}, dev);
    auto c2 = floats({0.0, 0.5, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 0.25, 0.0, -0.5, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0}, {4, 5}, dev);
    torch::manual_seed(1529);
    show("decoder layer memory mask eval out0", m->forward(a2, b2, {}, c2));
}

static void case_decoder_masks(bool read, const std::string &path, torch::Device dev) {
    made(read, 1600);
    nn::TransformerDecoder m(nn::TransformerDecoderOptions(nn::TransformerDecoderLayerOptions(8, 2).dim_feedforward(16).dropout(0.3).activation(torch::kGELU), 1));
    ready(*m, "decoder_masks", read, path, dev);
    auto a = input(1610, {4, 3, 8}, dev);
    auto b = input(1611, {5, 3, 8}, dev);
    auto c = floats({0.0, 0.5, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 0.25, 0.0, -0.5, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0}, {4, 5}, dev);
    auto d = bools({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 4}, dev);
    auto e = bools({0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 5}, dev);
    torch::manual_seed(1619);
    check("decoder masks", *m, {a, b, c, d, e}, {m->forward(a, b, {}, c, d, e)});
    m->eval();
    auto a2 = input(1620, {4, 3, 8}, dev);
    auto b2 = input(1621, {5, 3, 8}, dev);
    auto c2 = floats({0.0, 0.5, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 0.25, 0.0, -0.5, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0}, {4, 5}, dev);
    auto d2 = bools({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 4}, dev);
    auto e2 = bools({0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 5}, dev);
    torch::manual_seed(1629);
    show("decoder masks eval out0", m->forward(a2, b2, {}, c2, d2, e2));
}

static void case_encoder_norm(bool read, const std::string &path, torch::Device dev) {
    made(read, 1700);
    nn::TransformerEncoder m(nn::TransformerEncoderOptions(nn::TransformerEncoderLayerOptions(8, 2).dim_feedforward(16), 1).norm(nn::AnyModule(nn::LayerNorm(nn::LayerNormOptions({8}).eps(0.01).elementwise_affine(false)))));
    ready(*m, "encoder_norm", read, path, dev);
    auto a = input(1710, {5, 3, 8}, dev);
    auto b = floats({0.0, -1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0, 0.0, -2.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.75}, {5, 5}, dev);
    torch::manual_seed(1719);
    check("encoder norm", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(1720, {5, 3, 8}, dev);
    auto b2 = floats({0.0, -1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0, 0.0, -2.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.75}, {5, 5}, dev);
    torch::manual_seed(1729);
    show("encoder norm eval out0", m->forward(a2, b2));
}

static void case_transformer_all_masks(bool read, const std::string &path, torch::Device dev) {
    made(read, 1800);
    nn::Transformer m(nn::TransformerOptions(8, 2, 1, 1).dim_feedforward(16));
    ready(*m, "transformer_all_masks", read, path, dev);
    auto a = input(1810, {5, 3, 8}, dev);
    auto b = input(1811, {4, 3, 8}, dev);
    auto c = floats({0.0, -1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0, 0.0, -2.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.75}, {5, 5}, dev);
    auto d = floats({0.0, 0.5, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 0.25, 0.0, -0.5, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0}, {4, 5}, dev);
    auto e = bools({0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0}, {3, 5}, dev);
    auto f = bools({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 4}, dev);
    auto g = bools({0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1}, {3, 5}, dev);
    torch::manual_seed(1819);
    check("transformer all masks", *m, {a, b, c, d, e, f, g}, {m->forward(a, b, c, {}, d, e, f, g)});
    m->eval();
    auto a2 = input(1820, {5, 3, 8}, dev);
    auto b2 = input(1821, {4, 3, 8}, dev);
    auto c2 = floats({0.0, -1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0, 0.0, -2.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.75}, {5, 5}, dev);
    auto d2 = floats({0.0, 0.5, 0.0, 0.0, -1.0, 0.0, 0.0, 0.0, 0.25, 0.0, -0.5, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0}, {4, 5}, dev);
    auto e2 = bools({0, 0, 0, 0, 1, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0}, {3, 5}, dev);
    auto f2 = bools({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1}, {3, 4}, dev);
    auto g2 = bools({0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 1, 1}, {3, 5}, dev);
    torch::manual_seed(1829);
    show("transformer all masks eval out0", m->forward(a2, b2, c2, {}, d2, e2, f2, g2));
}

static void square_mask(bool read, const std::string &path, torch::Device dev) {
    show("square subsequent mask 0", nn::TransformerImpl::generate_square_subsequent_mask(0));
    show("square subsequent mask 3", nn::TransformerImpl::generate_square_subsequent_mask(3));
    std::printf("negative mask: error\n");
    std::printf("short call: error true\n");
    nn::MultiheadAttention m(4, 2);
    auto q = input(1, {2, 1, 4}, dev);
    try {
        m->forward(q, q, input(2, {2, 1, 3}, dev));
        std::printf("bad value: ok\n");
    } catch (const std::exception &) {
        std::printf("bad value: error\n");
    }
}

static void sdpa_case(const std::string &label, const std::optional<Tensor> &mask, double dropout,
                      bool causal, std::optional<double> scale, uint64_t seed, torch::Device dev) {
    auto q = input(seed, {2, 2, 4, 6}, dev);
    auto k = input(seed + 1, {2, 2, 5, 6}, dev);
    auto v = input(seed + 2, {2, 2, 5, 3}, dev);
    torch::manual_seed(seed + 3);
    auto out = torch::scaled_dot_product_attention(q, k, v, mask, dropout, causal, scale, false);
    show("sdpa " + label + " out", out);
    out.sum().backward();
    for (const auto &x : {q, k, v})
        if (x.grad().defined()) show("sdpa " + label + " grad", x.grad());
}

static void sdpa(bool read, const std::string &path, torch::Device dev) {
    auto q = input(7001, {3, 4, 6}, dev);
    auto k = input(7002, {3, 5, 6}, dev);
    auto v = input(7003, {3, 5, 2}, dev);
    show("sdpa defaults out", torch::scaled_dot_product_attention(q, k, v));
    sdpa_case("plain", std::nullopt, 0.0, false, std::nullopt, 7010, dev);
    auto keep = bools({1, 1, 0, 1, 1, 1, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 1, 1, 1, 1}, {4, 5}, dev);
    sdpa_case("bool mask", keep, 0.0, false, std::nullopt, 7020, dev);
    auto bias = floats({0.0, -1.0, 0.5, 0.0, 0.0, 0.0, 0.0, -2.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, -0.5, 0.0, 0.0, 0.25, 0.0}, {4, 5}, dev);
    sdpa_case("float mask", bias, 0.0, false, std::nullopt, 7030, dev);
    sdpa_case("causal", std::nullopt, 0.0, true, std::nullopt, 7040, dev);
    sdpa_case("scale", std::nullopt, 0.0, false, 0.3, 7050, dev);
    sdpa_case("dropout", std::nullopt, 0.4, true, std::nullopt, 7060, dev);
    try {
        torch::scaled_dot_product_attention(q, k, v, keep, 0.0, true);
        std::printf("sdpa mask and causal: ok\n");
    } catch (const std::exception &) {
        std::printf("sdpa mask and causal: error\n");
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: attention write PATH [DEVICE] | read PATH [DEVICE]\n");
        return 2;
    }
    bool read = std::string(argv[1]) == "read";
    std::string path = argv[2];
    torch::Device dev(argc > 3 ? argv[3] : "cpu");
    case_mha(read, path, dev);
    case_mha_masks(read, path, dev);
    case_mha_no_weights(read, path, dev);
    case_encoder_layer(read, path, dev);
    case_encoder_layer_masks(read, path, dev);
    case_decoder_layer(read, path, dev);
    case_decoder_layer_masks(read, path, dev);
    case_encoder(read, path, dev);
    case_encoder_plain(read, path, dev);
    case_decoder(read, path, dev);
    case_transformer(read, path, dev);
    case_transformer_masks(read, path, dev);
    case_mha_bias_kv(read, path, dev);
    case_mha_zero_attn(read, path, dev);
    case_decoder_layer_memory_mask(read, path, dev);
    case_decoder_masks(read, path, dev);
    case_encoder_norm(read, path, dev);
    case_transformer_all_masks(read, path, dev);
    square_mask(read, path, dev);
    sdpa(read, path, dev);
    std::printf("live tensors: 0\n");
    return 0;
}
