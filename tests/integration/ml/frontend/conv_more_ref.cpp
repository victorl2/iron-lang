// conv_more_ref.cpp -- the native C++ side of conv_more.iron (#2813): the same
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

static void case_conv_transpose1d(bool read, const std::string &path, torch::Device dev) {
    made(read, 100);
    nn::ConvTranspose1d m(4, 3, 3);
    ready(*m, "conv_transpose1d", read, path, dev);
    auto a = input(110, {2, 4, 5}, dev);
    torch::manual_seed(119);
    check("conv transpose1d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(120, {2, 4, 5}, dev);
    torch::manual_seed(129);
    show("conv transpose1d eval out0", m->forward(a2));
}

static void case_conv_transpose1d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 200);
    nn::ConvTranspose1d m(nn::ConvTranspose1dOptions(4, 6, 3).stride(2).padding(1).output_padding(1).groups(2).bias(false).dilation(1));
    ready(*m, "conv_transpose1d_options", read, path, dev);
    auto a = input(210, {2, 4, 5}, dev);
    torch::manual_seed(219);
    check("conv transpose1d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(220, {2, 4, 5}, dev);
    torch::manual_seed(229);
    show("conv transpose1d options eval out0", m->forward(a2));
}

static void case_conv_transpose1d_output_size(bool read, const std::string &path, torch::Device dev) {
    made(read, 300);
    nn::ConvTranspose1d m(nn::ConvTranspose1dOptions(4, 2, 3).stride(2).padding(1));
    ready(*m, "conv_transpose1d_output_size", read, path, dev);
    auto a = input(310, {2, 4, 5}, dev);
    torch::manual_seed(319);
    check("conv transpose1d output size", *m, {a}, {m->forward(a, std::vector<int64_t>{10})});
    m->eval();
    auto a2 = input(320, {2, 4, 5}, dev);
    torch::manual_seed(329);
    show("conv transpose1d output size eval out0", m->forward(a2, std::vector<int64_t>{10}));
}

static void case_conv_transpose2d(bool read, const std::string &path, torch::Device dev) {
    made(read, 400);
    nn::ConvTranspose2d m(4, 3, 3);
    ready(*m, "conv_transpose2d", read, path, dev);
    auto a = input(410, {2, 4, 4, 5}, dev);
    torch::manual_seed(419);
    check("conv transpose2d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(420, {2, 4, 4, 5}, dev);
    torch::manual_seed(429);
    show("conv transpose2d eval out0", m->forward(a2));
}

static void case_conv_transpose2d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 500);
    nn::ConvTranspose2d m(nn::ConvTranspose2dOptions(4, 6, 3).stride(2).padding(1).output_padding(1).groups(2).bias(false).dilation(1));
    ready(*m, "conv_transpose2d_options", read, path, dev);
    auto a = input(510, {2, 4, 4, 5}, dev);
    torch::manual_seed(519);
    check("conv transpose2d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(520, {2, 4, 4, 5}, dev);
    torch::manual_seed(529);
    show("conv transpose2d options eval out0", m->forward(a2));
}

static void case_conv_transpose2d_output_size(bool read, const std::string &path, torch::Device dev) {
    made(read, 600);
    nn::ConvTranspose2d m(nn::ConvTranspose2dOptions(4, 2, 3).stride(2).padding(1));
    ready(*m, "conv_transpose2d_output_size", read, path, dev);
    auto a = input(610, {2, 4, 4, 5}, dev);
    torch::manual_seed(619);
    check("conv transpose2d output size", *m, {a}, {m->forward(a, std::vector<int64_t>{8, 10})});
    m->eval();
    auto a2 = input(620, {2, 4, 4, 5}, dev);
    torch::manual_seed(629);
    show("conv transpose2d output size eval out0", m->forward(a2, std::vector<int64_t>{8, 10}));
}

static void case_conv_transpose3d(bool read, const std::string &path, torch::Device dev) {
    made(read, 700);
    nn::ConvTranspose3d m(4, 3, 3);
    ready(*m, "conv_transpose3d", read, path, dev);
    auto a = input(710, {1, 4, 3, 4, 3}, dev);
    torch::manual_seed(719);
    check("conv transpose3d", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(720, {1, 4, 3, 4, 3}, dev);
    torch::manual_seed(729);
    show("conv transpose3d eval out0", m->forward(a2));
}

static void case_conv_transpose3d_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 800);
    nn::ConvTranspose3d m(nn::ConvTranspose3dOptions(4, 6, 3).stride(2).padding(1).output_padding(1).groups(2).bias(false).dilation(1));
    ready(*m, "conv_transpose3d_options", read, path, dev);
    auto a = input(810, {1, 4, 3, 4, 3}, dev);
    torch::manual_seed(819);
    check("conv transpose3d options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(820, {1, 4, 3, 4, 3}, dev);
    torch::manual_seed(829);
    show("conv transpose3d options eval out0", m->forward(a2));
}

static void case_conv_transpose3d_output_size(bool read, const std::string &path, torch::Device dev) {
    made(read, 900);
    nn::ConvTranspose3d m(nn::ConvTranspose3dOptions(4, 2, 3).stride(2).padding(1));
    ready(*m, "conv_transpose3d_output_size", read, path, dev);
    auto a = input(910, {1, 4, 3, 4, 3}, dev);
    torch::manual_seed(919);
    check("conv transpose3d output size", *m, {a}, {m->forward(a, std::vector<int64_t>{6, 8, 6})});
    m->eval();
    auto a2 = input(920, {1, 4, 3, 4, 3}, dev);
    torch::manual_seed(929);
    show("conv transpose3d output size eval out0", m->forward(a2, std::vector<int64_t>{6, 8, 6}));
}

static void case_conv_transpose1d_dilation(bool read, const std::string &path, torch::Device dev) {
    made(read, 1000);
    nn::ConvTranspose1d m(nn::ConvTranspose1dOptions(4, 3, 3).stride(2).padding(1).dilation(2));
    ready(*m, "conv_transpose1d_dilation", read, path, dev);
    auto a = input(1010, {2, 4, 5}, dev);
    torch::manual_seed(1019);
    check("conv transpose1d dilation", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1020, {2, 4, 5}, dev);
    torch::manual_seed(1029);
    show("conv transpose1d dilation eval out0", m->forward(a2));
}

static void case_conv_transpose2d_each(bool read, const std::string &path, torch::Device dev) {
    made(read, 1100);
    nn::ConvTranspose2d m(nn::ConvTranspose2dOptions(4, 3, {3, 2}).stride({2, 1}).padding({1, 0}).output_padding({1, 0}).dilation({1, 2}));
    ready(*m, "conv_transpose2d_each", read, path, dev);
    auto a = input(1110, {2, 4, 4, 5}, dev);
    torch::manual_seed(1119);
    check("conv transpose2d each", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1120, {2, 4, 4, 5}, dev);
    torch::manual_seed(1129);
    show("conv transpose2d each eval out0", m->forward(a2));
}

static void case_conv_transpose3d_each(bool read, const std::string &path, torch::Device dev) {
    made(read, 1200);
    nn::ConvTranspose3d m(nn::ConvTranspose3dOptions(4, 3, {3, 2, 1}).stride({2, 1, 2}).padding({1, 0, 0}).output_padding({1, 0, 1}).dilation({1, 2, 1}));
    ready(*m, "conv_transpose3d_each", read, path, dev);
    auto a = input(1210, {1, 4, 3, 4, 3}, dev);
    torch::manual_seed(1219);
    check("conv transpose3d each", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1220, {1, 4, 3, 4, 3}, dev);
    torch::manual_seed(1229);
    show("conv transpose3d each eval out0", m->forward(a2));
}

static void case_unfold(bool read, const std::string &path, torch::Device dev) {
    made(read, 1300);
    nn::Unfold m(nn::UnfoldOptions({2, 3}));
    ready(*m, "unfold", read, path, dev);
    auto a = input(1310, {2, 3, 4, 5}, dev);
    torch::manual_seed(1319);
    check("unfold", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1320, {2, 3, 4, 5}, dev);
    torch::manual_seed(1329);
    show("unfold eval out0", m->forward(a2));
}

static void case_unfold_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 1400);
    nn::Unfold m(nn::UnfoldOptions(2).dilation({2, 1}).padding(1).stride({1, 2}));
    ready(*m, "unfold_options", read, path, dev);
    auto a = input(1410, {2, 3, 5, 6}, dev);
    torch::manual_seed(1419);
    check("unfold options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1420, {2, 3, 5, 6}, dev);
    torch::manual_seed(1429);
    show("unfold options eval out0", m->forward(a2));
}

static void case_fold(bool read, const std::string &path, torch::Device dev) {
    made(read, 1500);
    nn::Fold m(nn::FoldOptions({4, 5}, {2, 3}));
    ready(*m, "fold", read, path, dev);
    auto a = input(1510, {2, 18, 9}, dev);
    torch::manual_seed(1519);
    check("fold", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1520, {2, 18, 9}, dev);
    torch::manual_seed(1529);
    show("fold eval out0", m->forward(a2));
}

static void case_fold_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 1600);
    nn::Fold m(nn::FoldOptions({5, 6}, 2).dilation(1).padding(1).stride(2));
    ready(*m, "fold_options", read, path, dev);
    auto a = input(1610, {2, 12, 12}, dev);
    torch::manual_seed(1619);
    check("fold options", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1620, {2, 12, 12}, dev);
    torch::manual_seed(1629);
    show("fold options eval out0", m->forward(a2));
}

static void case_fold_each(bool read, const std::string &path, torch::Device dev) {
    made(read, 1700);
    nn::Fold m(nn::FoldOptions({6, 7}, {2, 2}).dilation({2, 1}).padding({1, 0}).stride({1, 2}));
    ready(*m, "fold_each", read, path, dev);
    auto a = input(1710, {2, 12, 18}, dev);
    torch::manual_seed(1719);
    check("fold each", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1720, {2, 12, 18}, dev);
    torch::manual_seed(1729);
    show("fold each eval out0", m->forward(a2));
}

static void case_upsample_nearest(bool read, const std::string &path, torch::Device dev) {
    made(read, 1800);
    nn::Upsample m(nn::UpsampleOptions().scale_factor(std::vector<double>{2.0, 1.5}).mode(torch::kNearest));
    ready(*m, "upsample_nearest", read, path, dev);
    auto a = input(1810, {2, 3, 4, 4}, dev);
    torch::manual_seed(1819);
    check("upsample nearest", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1820, {2, 3, 4, 4}, dev);
    torch::manual_seed(1829);
    show("upsample nearest eval out0", m->forward(a2));
}

static void case_upsample_linear(bool read, const std::string &path, torch::Device dev) {
    made(read, 1900);
    nn::Upsample m(nn::UpsampleOptions().size(std::vector<int64_t>{7}).mode(torch::kLinear).align_corners(true));
    ready(*m, "upsample_linear", read, path, dev);
    auto a = input(1910, {2, 3, 4}, dev);
    torch::manual_seed(1919);
    check("upsample linear", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(1920, {2, 3, 4}, dev);
    torch::manual_seed(1929);
    show("upsample linear eval out0", m->forward(a2));
}

static void case_upsample_bilinear(bool read, const std::string &path, torch::Device dev) {
    made(read, 2000);
    nn::Upsample m(nn::UpsampleOptions().size(std::vector<int64_t>{5, 7}).mode(torch::kBilinear).align_corners(false));
    ready(*m, "upsample_bilinear", read, path, dev);
    auto a = input(2010, {2, 3, 4, 4}, dev);
    torch::manual_seed(2019);
    check("upsample bilinear", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2020, {2, 3, 4, 4}, dev);
    torch::manual_seed(2029);
    show("upsample bilinear eval out0", m->forward(a2));
}

static void case_upsample_bicubic(bool read, const std::string &path, torch::Device dev) {
    made(read, 2100);
    nn::Upsample m(nn::UpsampleOptions().scale_factor(std::vector<double>{1.5, 2.0}).mode(torch::kBicubic));
    ready(*m, "upsample_bicubic", read, path, dev);
    auto a = input(2110, {2, 3, 4, 4}, dev);
    torch::manual_seed(2119);
    check("upsample bicubic", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2120, {2, 3, 4, 4}, dev);
    torch::manual_seed(2129);
    show("upsample bicubic eval out0", m->forward(a2));
}

static void case_upsample_trilinear(bool read, const std::string &path, torch::Device dev) {
    made(read, 2200);
    nn::Upsample m(nn::UpsampleOptions().size(std::vector<int64_t>{3, 5, 4}).mode(torch::kTrilinear).align_corners(true));
    ready(*m, "upsample_trilinear", read, path, dev);
    auto a = input(2210, {1, 2, 2, 3, 3}, dev);
    torch::manual_seed(2219);
    check("upsample trilinear", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2220, {1, 2, 2, 3, 3}, dev);
    torch::manual_seed(2229);
    show("upsample trilinear eval out0", m->forward(a2));
}

static void case_pixel_shuffle(bool read, const std::string &path, torch::Device dev) {
    made(read, 2300);
    nn::PixelShuffle m(2);
    ready(*m, "pixel_shuffle", read, path, dev);
    auto a = input(2310, {2, 8, 3, 3}, dev);
    torch::manual_seed(2319);
    check("pixel shuffle", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2320, {2, 8, 3, 3}, dev);
    torch::manual_seed(2329);
    show("pixel shuffle eval out0", m->forward(a2));
}

static void case_pixel_unshuffle(bool read, const std::string &path, torch::Device dev) {
    made(read, 2400);
    nn::PixelUnshuffle m(2);
    ready(*m, "pixel_unshuffle", read, path, dev);
    auto a = input(2410, {2, 2, 6, 4}, dev);
    torch::manual_seed(2419);
    check("pixel unshuffle", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2420, {2, 2, 6, 4}, dev);
    torch::manual_seed(2429);
    show("pixel unshuffle eval out0", m->forward(a2));
}

static void case_unflatten(bool read, const std::string &path, torch::Device dev) {
    made(read, 2500);
    nn::Unflatten m(1, std::vector<int64_t>{2, 3});
    ready(*m, "unflatten", read, path, dev);
    auto a = input(2510, {4, 6, 5}, dev);
    torch::manual_seed(2519);
    check("unflatten", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2520, {4, 6, 5}, dev);
    torch::manual_seed(2529);
    show("unflatten eval out0", m->forward(a2));
}

static void case_unflatten_last(bool read, const std::string &path, torch::Device dev) {
    made(read, 2600);
    nn::Unflatten m(nn::UnflattenOptions(-1, {5, 1}));
    ready(*m, "unflatten_last", read, path, dev);
    auto a = input(2610, {4, 6, 5}, dev);
    torch::manual_seed(2619);
    check("unflatten last", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = input(2620, {4, 6, 5}, dev);
    torch::manual_seed(2629);
    show("unflatten last eval out0", m->forward(a2));
}

static void case_embedding_bag(bool read, const std::string &path, torch::Device dev) {
    made(read, 2700);
    nn::EmbeddingBag m(10, 4);
    ready(*m, "embedding_bag", read, path, dev);
    auto a = ints({1, 2, 4, 5, 4, 3, 9, 0, 0, 2, 2, 7}, {4, 3}, dev);
    torch::manual_seed(2719);
    check("embedding bag", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = ints({1, 2, 4, 5, 4, 3, 9, 0, 0, 2, 2, 7}, {4, 3}, dev);
    torch::manual_seed(2729);
    show("embedding bag eval out0", m->forward(a2));
}

static void case_embedding_bag_offsets(bool read, const std::string &path, torch::Device dev) {
    made(read, 2800);
    nn::EmbeddingBag m(nn::EmbeddingBagOptions(10, 4).mode(torch::kSum));
    ready(*m, "embedding_bag_offsets", read, path, dev);
    auto a = ints({1, 2, 4, 5, 4, 3, 2, 9}, {8}, dev);
    auto b = ints({0, 3, 4}, {3}, dev);
    auto c = unit(2812, {8}, dev);
    torch::manual_seed(2819);
    check("embedding bag offsets", *m, {a, b, c}, {m->forward(a, b, c)});
    m->eval();
    auto a2 = ints({1, 2, 4, 5, 4, 3, 2, 9}, {8}, dev);
    auto b2 = ints({0, 3, 4}, {3}, dev);
    auto c2 = unit(2822, {8}, dev);
    torch::manual_seed(2829);
    show("embedding bag offsets eval out0", m->forward(a2, b2, c2));
}

static void case_embedding_bag_max(bool read, const std::string &path, torch::Device dev) {
    made(read, 2900);
    nn::EmbeddingBag m(nn::EmbeddingBagOptions(10, 4).max_norm(1.0).mode(torch::kMax).include_last_offset(true).padding_idx(2));
    ready(*m, "embedding_bag_max", read, path, dev);
    auto a = ints({1, 2, 4, 5, 4, 3, 2, 9}, {8}, dev);
    auto b = ints({0, 3, 4, 8}, {4}, dev);
    torch::manual_seed(2919);
    check("embedding bag max", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = ints({1, 2, 4, 5, 4, 3, 2, 9}, {8}, dev);
    auto b2 = ints({0, 3, 4, 8}, {4}, dev);
    torch::manual_seed(2929);
    show("embedding bag max eval out0", m->forward(a2, b2));
}

static void case_embedding_bag_by_freq(bool read, const std::string &path, torch::Device dev) {
    made(read, 3000);
    nn::EmbeddingBag m(nn::EmbeddingBagOptions(10, 4).scale_grad_by_freq(true));
    ready(*m, "embedding_bag_by_freq", read, path, dev);
    auto a = ints({1, 2, 4, 5, 4, 3, 9, 0, 0, 2, 2, 7}, {4, 3}, dev);
    torch::manual_seed(3019);
    check("embedding bag by freq", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = ints({1, 2, 4, 5, 4, 3, 9, 0, 0, 2, 2, 7}, {4, 3}, dev);
    torch::manual_seed(3029);
    show("embedding bag by freq eval out0", m->forward(a2));
}

static void case_embedding_bag_sparse(bool read, const std::string &path, torch::Device dev) {
    made(read, 3100);
    nn::EmbeddingBag m(nn::EmbeddingBagOptions(10, 4).mode(torch::kSum).sparse(true));
    ready(*m, "embedding_bag_sparse", read, path, dev);
    auto a = ints({1, 2, 4, 5, 4, 3, 9, 0, 0, 2, 2, 7}, {4, 3}, dev);
    torch::manual_seed(3119);
    check("embedding bag sparse", *m, {a}, {m->forward(a)});
    m->eval();
    auto a2 = ints({1, 2, 4, 5, 4, 3, 9, 0, 0, 2, 2, 7}, {4, 3}, dev);
    torch::manual_seed(3129);
    show("embedding bag sparse eval out0", m->forward(a2));
}

static void case_embedding_bag_norm_weights(bool read, const std::string &path, torch::Device dev) {
    made(read, 3200);
    nn::EmbeddingBag m(nn::EmbeddingBagOptions(10, 4).max_norm(1.0).norm_type(1.0).mode(torch::kSum));
    ready(*m, "embedding_bag_norm_weights", read, path, dev);
    auto a = ints({1, 2, 4, 5, 4, 3, 9, 0, 0, 2, 2, 7}, {4, 3}, dev);
    auto b = unit(3211, {4, 3}, dev);
    torch::manual_seed(3219);
    check("embedding bag norm weights", *m, {a, b}, {m->forward(a, {}, b)});
    m->eval();
    auto a2 = ints({1, 2, 4, 5, 4, 3, 9, 0, 0, 2, 2, 7}, {4, 3}, dev);
    auto b2 = unit(3221, {4, 3}, dev);
    torch::manual_seed(3229);
    show("embedding bag norm weights eval out0", m->forward(a2, {}, b2));
}

static void case_bilinear(bool read, const std::string &path, torch::Device dev) {
    made(read, 3300);
    nn::Bilinear m(3, 4, 2);
    ready(*m, "bilinear", read, path, dev);
    auto a = input(3310, {5, 3}, dev);
    auto b = input(3311, {5, 4}, dev);
    torch::manual_seed(3319);
    check("bilinear", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(3320, {5, 3}, dev);
    auto b2 = input(3321, {5, 4}, dev);
    torch::manual_seed(3329);
    show("bilinear eval out0", m->forward(a2, b2));
}

static void case_bilinear_no_bias(bool read, const std::string &path, torch::Device dev) {
    made(read, 3400);
    nn::Bilinear m(nn::BilinearOptions(3, 4, 2).bias(false));
    ready(*m, "bilinear_no_bias", read, path, dev);
    auto a = input(3410, {5, 3}, dev);
    auto b = input(3411, {5, 4}, dev);
    torch::manual_seed(3419);
    check("bilinear no bias", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(3420, {5, 3}, dev);
    auto b2 = input(3421, {5, 4}, dev);
    torch::manual_seed(3429);
    show("bilinear no bias eval out0", m->forward(a2, b2));
}

static void case_cosine_similarity(bool read, const std::string &path, torch::Device dev) {
    made(read, 3500);
    nn::CosineSimilarity m;
    ready(*m, "cosine_similarity", read, path, dev);
    auto a = input(3510, {5, 3}, dev);
    auto b = input(3511, {5, 3}, dev);
    torch::manual_seed(3519);
    check("cosine similarity", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(3520, {5, 3}, dev);
    auto b2 = input(3521, {5, 3}, dev);
    torch::manual_seed(3529);
    show("cosine similarity eval out0", m->forward(a2, b2));
}

static void case_cosine_similarity_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3600);
    nn::CosineSimilarity m(nn::CosineSimilarityOptions().dim(0).eps(0.1));
    ready(*m, "cosine_similarity_options", read, path, dev);
    auto a = input(3610, {5, 3}, dev);
    auto b = input(3611, {5, 3}, dev);
    torch::manual_seed(3619);
    check("cosine similarity options", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(3620, {5, 3}, dev);
    auto b2 = input(3621, {5, 3}, dev);
    torch::manual_seed(3629);
    show("cosine similarity options eval out0", m->forward(a2, b2));
}

static void case_pairwise_distance(bool read, const std::string &path, torch::Device dev) {
    made(read, 3700);
    nn::PairwiseDistance m;
    ready(*m, "pairwise_distance", read, path, dev);
    auto a = input(3710, {5, 3}, dev);
    auto b = input(3711, {5, 3}, dev);
    torch::manual_seed(3719);
    check("pairwise distance", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(3720, {5, 3}, dev);
    auto b2 = input(3721, {5, 3}, dev);
    torch::manual_seed(3729);
    show("pairwise distance eval out0", m->forward(a2, b2));
}

static void case_pairwise_distance_options(bool read, const std::string &path, torch::Device dev) {
    made(read, 3800);
    nn::PairwiseDistance m(nn::PairwiseDistanceOptions().p(1.0).eps(0.001).keepdim(true));
    ready(*m, "pairwise_distance_options", read, path, dev);
    auto a = input(3810, {5, 3}, dev);
    auto b = input(3811, {5, 3}, dev);
    torch::manual_seed(3819);
    check("pairwise distance options", *m, {a, b}, {m->forward(a, b)});
    m->eval();
    auto a2 = input(3820, {5, 3}, dev);
    auto b2 = input(3821, {5, 3}, dev);
    torch::manual_seed(3829);
    show("pairwise distance options eval out0", m->forward(a2, b2));
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: conv_more write PATH [DEVICE] | read PATH [DEVICE]\n");
        return 2;
    }
    bool read = std::string(argv[1]) == "read";
    std::string path = argv[2];
    torch::Device dev(argc > 3 ? argv[3] : "cpu");
    // As the Iron side: cuDNN's deterministic algorithms (#2811).
    at::globalContext().setDeterministicCuDNN(true);
    at::globalContext().setBenchmarkCuDNN(false);
    case_conv_transpose1d(read, path, dev);
    case_conv_transpose1d_options(read, path, dev);
    case_conv_transpose1d_output_size(read, path, dev);
    case_conv_transpose2d(read, path, dev);
    case_conv_transpose2d_options(read, path, dev);
    case_conv_transpose2d_output_size(read, path, dev);
    case_conv_transpose3d(read, path, dev);
    case_conv_transpose3d_options(read, path, dev);
    case_conv_transpose3d_output_size(read, path, dev);
    case_conv_transpose1d_dilation(read, path, dev);
    case_conv_transpose2d_each(read, path, dev);
    case_conv_transpose3d_each(read, path, dev);
    case_unfold(read, path, dev);
    case_unfold_options(read, path, dev);
    case_fold(read, path, dev);
    case_fold_options(read, path, dev);
    case_fold_each(read, path, dev);
    case_upsample_nearest(read, path, dev);
    case_upsample_linear(read, path, dev);
    case_upsample_bilinear(read, path, dev);
    case_upsample_bicubic(read, path, dev);
    case_upsample_trilinear(read, path, dev);
    case_pixel_shuffle(read, path, dev);
    case_pixel_unshuffle(read, path, dev);
    case_unflatten(read, path, dev);
    case_unflatten_last(read, path, dev);
    case_embedding_bag(read, path, dev);
    case_embedding_bag_offsets(read, path, dev);
    case_embedding_bag_max(read, path, dev);
    case_embedding_bag_by_freq(read, path, dev);
    case_embedding_bag_sparse(read, path, dev);
    case_embedding_bag_norm_weights(read, path, dev);
    case_bilinear(read, path, dev);
    case_bilinear_no_bias(read, path, dev);
    case_cosine_similarity(read, path, dev);
    case_cosine_similarity_options(read, path, dev);
    case_pairwise_distance(read, path, dev);
    case_pairwise_distance_options(read, path, dev);
    std::printf("live tensors: 0\n");
    return 0;
}
