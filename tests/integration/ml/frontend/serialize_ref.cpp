// serialize_ref.cpp -- the native C++ side of serialize.iron (#1100,
// slice 3a): the same archive written and read through LibTorch's C++
// API, printed the same way.
#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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
    torch::Tensor c = t.detach().cpu().to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s%s sizes=[%s] grad=%d values=[%s]\n", label.c_str(),
                c10::toString(t.scalar_type()), iron_ref::on(t).c_str(), sizes.c_str(), t.requires_grad() ? 1 : 0,
                vals.c_str());
}

// Every tensor is made on dev and saved from there.
static void write(const std::string &path, torch::Device dev) {
    auto weight =
        torch::tensor({0.5f, -1.25f, 2.0f, 3.5f, -0.75f, 1.0f}).reshape({2, 3}).to(dev).requires_grad_();
    auto mean = torch::tensor({0.1, 0.2, 0.3}, torch::kDouble).to(dev);
    auto counts = torch::tensor({3, 1, 4, 1, 5}, torch::kLong).to(dev);
    torch::serialize::OutputArchive a;
    a.write("weight", weight);
    a.write("running_mean", mean, true);
    a.write("counts", counts);
    a.write("step", c10::IValue(int64_t{42}));
    a.write("lr", c10::IValue(0.001));
    a.write("flag", c10::IValue(true));
    a.write("name", c10::IValue(std::string("iron ml")));
    torch::serialize::OutputArchive sub;
    sub.write("bias", torch::tensor({-1.0, 1.0}, torch::kDouble).to(dev));
    sub.write("depth", c10::IValue(int64_t{2}));
    a.write("sub", sub);
    a.save_to(path);
    torch::save(std::vector<torch::Tensor>{mean, counts}, path + ".list");
    try {
        a.save_to("/nonexistent-dir/x.pt");
        std::printf("save to a missing directory: ok\n");
    } catch (const std::exception &) {
        std::printf("save to a missing directory: error\n");
    }
    std::printf("written\n");
}

// The archive is loaded to dev; the tensor list is loaded without naming
// a device, so its tensors are where they were saved.
static void read(const std::string &path, torch::Device dev) {
    torch::serialize::InputArchive a;
    a.load_from(path, dev);
    std::string keys;
    for (const auto &k : a.keys()) {
        if (!keys.empty()) keys += ",";
        keys += k;
    }
    std::printf("keys: %s\n", keys.c_str());
    torch::Tensor t;
    a.read("weight", t);
    show("weight", t);
    torch::Tensor m;
    a.read("running_mean", m, true);
    show("running_mean", m);
    torch::Tensor c;
    a.read("counts", c);
    show("counts", c);
    c10::IValue v;
    a.read("step", v);
    std::printf("step: %lld\n", (long long)v.toInt());
    a.read("lr", v);
    std::printf("lr: %llu\n", (unsigned long long)bits(v.toDouble()));
    a.read("flag", v);
    std::printf("flag: %s\n", v.toBool() ? "true" : "false");
    a.read("name", v);
    std::printf("name: %s\n", v.toStringRef().c_str());
    a.read("lr", v);
    std::printf("lr as int: error %s\n", v.isInt() ? "false" : "true");
    torch::Tensor missing;
    std::printf("missing: %s\n", a.try_read("missing", missing) ? "present" : "absent");
    try {
        a.read("missing", missing);
        std::printf("read missing: ok\n");
    } catch (const std::exception &) {
        std::printf("read missing: error\n");
    }
    torch::serialize::InputArchive sub;
    a.read("sub", sub);
    torch::Tensor bias;
    sub.read("bias", bias);
    show("sub.bias", bias);
    sub.read("depth", v);
    std::printf("sub.depth: %lld\n", (long long)v.toInt());
    std::vector<torch::Tensor> ts;
    torch::load(ts, path + ".list");
    std::printf("list: %zu\n", ts.size());
    for (size_t i = 0; i < ts.size(); i++) show("list[" + std::to_string(i) + "]", ts[i]);
    try {
        torch::serialize::InputArchive absent;
        absent.load_from(path + ".absent");
        std::printf("absent file: ok\n");
    } catch (const std::exception &) {
        std::printf("absent file: error\n");
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: serialize_ref write|read PATH [DEVICE]\n");
        return 2;
    }
    torch::Device dev = iron_ref::device(argc, argv, 3);
    if (std::string(argv[1]) == "write") write(argv[2], dev);
    else read(argv[2], dev);
    std::printf("live tensors: 0\n");
    return 0;
}
