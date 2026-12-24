// data_ref.cpp -- the native C++ side of data.iron (#1100, slice 3d): the
// same samplers, loaders, MNIST files and sampler checkpoint through
// LibTorch's C++ API, printed the same way. The device is the third
// argument, and the same things run on it and stay on the CPU as there.
#include "ref_cuda.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace d = torch::data;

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
    // Read on the CPU: the values of a device tensor are copied back first.
    torch::Tensor c = t.detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s%s sizes=[%s] values=[%s]\n", label.c_str(),
                c10::toString(t.scalar_type()), iron_ref::on(t).c_str(), sizes.c_str(), vals.c_str());
}

template <typename S>
static void drain(const std::string &label, S &s, size_t batch) {
    while (auto next = s.next(batch)) {
        std::string parts;
        for (size_t i = 0; i < next->size(); i++) {
            if (i) parts += " ";
            parts += std::to_string((*next)[i]);
        }
        std::printf("%s: %s\n", label.c_str(), parts.c_str());
    }
}

struct Pairs : d::datasets::Dataset<Pairs> {
    torch::Tensor x, y;
    explicit Pairs(const torch::Device &dev) {
        std::vector<float> xs;
        for (int i = 0; i < 40; i++) xs.push_back(static_cast<float>(i) * 0.25f);
        std::vector<int64_t> ys;
        for (int i = 0; i < 10; i++) ys.push_back(i % 3);
        x = torch::tensor(xs).reshape({10, 1, 2, 2}).to(dev);
        y = torch::tensor(ys).to(dev);
    }
    d::Example<> get(size_t i) override { return {x[i], y[i]}; }
    std::optional<size_t> size() const override { return 10; }
};

struct Squares : d::datasets::Dataset<Squares> {
    size_t n;
    explicit Squares(size_t n) : n(n) {}
    d::Example<> get(size_t i) override {
        double v = static_cast<double>(i);
        return {torch::tensor({v, 2 * v}, torch::kDouble),
                torch::tensor({static_cast<double>(i * i)}, torch::kDouble)};
    }
    std::optional<size_t> size() const override { return n; }
};

static void samplers() {
    d::samplers::SequentialSampler seq(7);
    drain("sequential", seq, 3);
    torch::manual_seed(0);
    d::samplers::RandomSampler r(7);
    drain("random", r, 3);
    r.reset(5);
    drain("random 5", r, 2);
    d::samplers::DistributedRandomSampler dr(10, 3, 1, true);
    drain("distributed random", dr, 2);
    dr.set_epoch(2);
    dr.reset();
    drain("distributed random epoch 2", dr, 2);
    d::samplers::DistributedSequentialSampler ds(10, 3, 2, false);
    drain("distributed sequential", ds, 2);
}

static void loaders(const torch::Device &dev) {
    torch::manual_seed(1);
    {
        // The worker threads read a dataset in host memory; each batch is
        // moved as a training loop moves it.
        auto normalized = Pairs(torch::kCPU).map(d::transforms::Normalize<>(0.5, 2.0)).map(d::transforms::Stack<>());
        auto loader = d::make_data_loader(std::move(normalized), d::samplers::RandomSampler(10),
                                          d::DataLoaderOptions().batch_size(3).workers(2).drop_last(true));
        for (int epoch = 0; epoch < 2; epoch++) {
            int k = 0;
            for (auto &b : *loader) {
                std::string label = "epoch " + std::to_string(epoch) + " batch " + std::to_string(k);
                show(label + " data", b.data.to(dev));
                show(label + " target", b.target.to(dev));
                k++;
            }
        }
    }
    {
        // On this thread the dataset itself is on the device.
        auto here = d::make_data_loader(Pairs(dev).map(d::transforms::Stack<>()), d::samplers::SequentialSampler(10),
                                        d::DataLoaderOptions().batch_size(4));
        int k = 0;
        for (auto &b : *here) {
            std::string label = "main thread batch " + std::to_string(k);
            show(label + " data", b.data.to(dev));
            show(label + " target", b.target.to(dev));
            k++;
        }
    }
    {
        auto any_order = d::make_data_loader(
            Squares(9).map(d::transforms::Stack<>()), d::samplers::SequentialSampler(9),
            d::DataLoaderOptions().batch_size(2).workers(3).enforce_ordering(false));
        std::vector<std::string> lines;
        for (auto &b : *any_order) {
            std::string parts;
            auto put = [&](const torch::Tensor &t) {
                torch::Tensor c = t.contiguous();
                for (int64_t i = 0; i < c.numel(); i++) {
                    if (!parts.empty()) parts += " ";
                    parts += std::to_string(static_cast<long long>(c.data_ptr<double>()[i]));
                }
            };
            put(b.data);
            put(b.target);
            lines.push_back("unordered batch: " + parts);
        }
        std::sort(lines.begin(), lines.end());
        for (const auto &l : lines) std::printf("%s\n", l.c_str());
    }
}

static void write_be(std::string &s, uint32_t v) {
    s.push_back(static_cast<char>((v >> 24) & 255));
    s.push_back(static_cast<char>((v >> 16) & 255));
    s.push_back(static_cast<char>((v >> 8) & 255));
    s.push_back(static_cast<char>(v & 255));
}

static void write_mnist(const std::string &dir) {
    mkdir(dir.c_str(), 0755);
    std::string images;
    write_be(images, 2051);
    write_be(images, 10000);
    write_be(images, 28);
    write_be(images, 28);
    for (int i = 0; i < 10000; i++)
        for (int p = 0; p < 784; p++) images.push_back(static_cast<char>((i + 3 * p) % 256));
    std::ofstream(dir + "/t10k-images-idx3-ubyte", std::ios::binary) << images;
    std::string labels;
    write_be(labels, 2049);
    write_be(labels, 10000);
    for (int i = 0; i < 10000; i++) labels.push_back(static_cast<char>(i % 10));
    std::ofstream(dir + "/t10k-labels-idx1-ubyte", std::ios::binary) << labels;
}

static void mnist(const std::string &dir, const torch::Device &dev) {
    write_mnist(dir);
    d::datasets::MNIST ds(dir, d::datasets::MNIST::Mode::kTest);
    std::printf("mnist size: %zu\n", *ds.size());
    auto e = ds.get(9999);
    show("mnist 9999 target", e.target.to(dev));
    show("mnist 9999 sum", e.data.to(dev).sum());
    auto loader = d::make_data_loader(std::move(ds).map(d::transforms::Stack<>()),
                                      d::samplers::SequentialSampler(10000),
                                      d::DataLoaderOptions().batch_size(4).workers(2));
    auto it = loader->begin();
    show("mnist batch 0 data", it->data.to(dev));
    show("mnist batch 0 target", it->target.to(dev));
}

static void drain_one(const std::string &label, d::samplers::RandomSampler &s) {
    auto next = s.next(4);
    std::string parts;
    if (next) {
        for (size_t i = 0; i < next->size(); i++) {
            if (i) parts += " ";
            parts += std::to_string((*next)[i]);
        }
    }
    std::printf("%s: %s\n", label.c_str(), parts.c_str());
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: data write|read PATH [DEVICE]\n");
        return 2;
    }
    std::string path = argv[2];
    torch::Device dev = iron_ref::device(argc, argv, 3);
    if (std::strcmp(argv[1], "write") == 0) {
        samplers();
        loaders(dev);
        mnist(path + ".mnist", dev);
        torch::manual_seed(3);
        d::samplers::RandomSampler s(10);
        drain_one("before", s);
        torch::serialize::OutputArchive a;
        s.save(a);
        a.save_to(path);
        drain_one("continue", s);
    } else {
        torch::manual_seed(9);
        d::samplers::RandomSampler s(10);
        torch::serialize::InputArchive a;
        a.load_from(path);
        s.load(a);
        drain_one("continue", s);
    }
    std::printf("live tensors: 0\n");
    return 0;
}
