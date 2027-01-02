// pickle_ref.cpp -- the native C++ side of pickle.iron (#2815): the same
// value written with torch::pickle_save and read with torch::pickle_load,
// printed the same way.
//
//   pickle_ref write PATH [DEVICE] | read PATH [DEVICE]
#include <torch/script.h>
#include <torch/serialize.h>
#include <torch/torch.h>

#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

static std::string ints(c10::IntArrayRef xs) {
    std::string s;
    for (size_t i = 0; i < xs.size(); i++) {
        if (i) s += ",";
        s += std::to_string(xs[i]);
    }
    return s;
}

static std::string show_tensor(const torch::Tensor &t) {
    std::string vals;
    torch::Tensor c = t.detach().to(torch::kCPU).contiguous();
    bool integral = c.scalar_type() == torch::kLong || c.scalar_type() == torch::kBool;
    torch::Tensor flat = (integral ? c.to(torch::kLong) : c.to(torch::kDouble)).reshape({-1});
    for (int64_t i = 0; i < flat.numel(); i++) {
        if (i) vals += " ";
        vals += integral ? std::to_string(flat.data_ptr<int64_t>()[i])
                         : std::to_string(bits(flat.data_ptr<double>()[i]));
    }
    return "Tensor " + std::string(c10::toString(t.scalar_type())) + iron_ref::on(t) + " [" + ints(t.sizes()) +
           "] strides [" + ints(t.strides()) + "] " + vals;
}

static std::string printed(const c10::IValue &v) {
    std::ostringstream os;
    os << v;
    return os.str();
}

static void show(const c10::IValue &v, int depth, const std::string &label) {
    std::string p = std::string(2 * depth, ' ') + label;
    if (v.isNone()) {
        std::printf("%sNone\n", p.c_str());
    } else if (v.isBool()) {
        std::printf("%sBool %s\n", p.c_str(), v.toBool() ? "true" : "false");
    } else if (v.isInt()) {
        std::printf("%sInt %lld\n", p.c_str(), static_cast<long long>(v.toInt()));
    } else if (v.isDouble()) {
        std::printf("%sDouble %llu\n", p.c_str(), static_cast<unsigned long long>(bits(v.toDouble())));
    } else if (v.isString()) {
        std::printf("%sString %s\n", p.c_str(), v.toStringRef().c_str());
    } else if (v.isTensor()) {
        std::printf("%s%s\n", p.c_str(), show_tensor(v.toTensor()).c_str());
    } else if (v.isTuple()) {
        const auto &e = v.toTupleRef().elements();
        std::printf("%sTuple %zu %s\n", p.c_str(), e.size(), v.type()->annotation_str().c_str());
        for (const auto &x : e) show(x, depth + 1, "");
    } else if (v.isList()) {
        auto l = v.toListRef();
        std::printf("%sList %zu %s\n", p.c_str(), l.size(), v.type()->annotation_str().c_str());
        for (const auto &x : l) show(x, depth + 1, "");
    } else if (v.isGenericDict()) {
        auto d = v.toGenericDict();
        std::printf("%sDict %zu %s\n", p.c_str(), d.size(), v.type()->annotation_str().c_str());
        for (const auto &e : d) show(e.value(), depth + 1, printed(e.key()) + ": ");
    } else {
        std::printf("%s%s\n", p.c_str(), v.tagKind().c_str());
    }
}

static c10::IValue value(const torch::Device &device) {
    std::vector<double> vs;
    for (int i = 0; i < 12; i++) vs.push_back(static_cast<double>((i * 5 + 2) % 7 - 3) / 8.0);
    torch::Tensor base = torch::tensor(vs, torch::kDouble).reshape({3, 4}).to(device, torch::kFloat);
    c10::Dict<std::string, torch::Tensor> weights;
    weights.insert("base", base);
    weights.insert("view", base.t());
    weights.insert("row", base.select(0, 1));
    weights.insert("steps", torch::tensor({3, -1, 4}, torch::kLong).to(device));
    auto pair = c10::ivalue::Tuple::create({c10::IValue(int64_t{7}), c10::IValue(std::string("seven")),
                                            c10::IValue(0.375)});
    c10::List<int64_t> counts({1, 2, 3});
    c10::Dict<int64_t, std::string> by_id;
    by_id.insert(1, "one");
    by_id.insert(2, "two");
    c10::impl::GenericDict out(c10::StringType::get(), c10::AnyType::get());
    out.insert(std::string("weights"), weights);
    out.insert(std::string("pair"), pair);
    out.insert(std::string("counts"), counts);
    out.insert(std::string("by_id"), by_id);
    out.insert(std::string("flag"), true);
    out.insert(std::string("nothing"), c10::IValue());
    return out;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        std::printf("usage: pickle_ref write|read PATH [DEVICE]\n");
        return 2;
    }
    torch::Device device = iron_ref::device(argc, argv, 3);
    if (std::string(argv[1]) == "write") {
        c10::IValue v = value(device);
        std::vector<char> bytes = torch::pickle_save(v);
        std::ofstream(argv[2], std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        show(v, 0, "");
    } else {
        std::ifstream in(argv[2], std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        // Each tensor where it was written, which is the device both sides
        // write on: the Iron side reads to that device.
        c10::IValue v = torch::pickle_load(bytes);
        show(v, 0, "");
    }
    return 0;
}
