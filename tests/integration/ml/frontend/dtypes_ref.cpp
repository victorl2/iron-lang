// dtypes_ref.cpp -- the native C++ side of dtypes.iron (#2812): the same
// element types through the same steps with LibTorch's C++ API, printed
// the same way.
#include "ref_cuda.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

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
    Tensor source = t.is_complex() ? torch::view_as_real(t.detach()) : t;
    std::string vals;
    Tensor c = source.detach().to(torch::kCPU, torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s%s sizes=[%s] grad=%d values=[%s]\n", label.c_str(),
                c10::toString(t.scalar_type()), iron_ref::on(t).c_str(), sizes.c_str(), t.requires_grad() ? 1 : 0,
                vals.c_str());
}

// The result of an operation, or `error` where the element type has none.
static void step(const std::string &label, const std::function<Tensor()> &f) {
    Tensor t;
    try {
        t = f();
    } catch (const std::exception &) {
        std::printf("%s: error\n", label.c_str());
        return;
    }
    show(label, t);
}

static bool is_signed(torch::Dtype d) { return d != torch::kUInt8 && d != torch::kBool; }
static bool floating(torch::Dtype d) { return c10::isFloatingType(d); }
static bool complex(torch::Dtype d) { return c10::isComplexType(d); }

static Tensor from_host(torch::Dtype d, torch::Device dev) {
    std::vector<double> values = is_signed(d) ? std::vector<double>{1.5, -2.25, 3.0, 0.0, 100.5, -0.5}
                                              : std::vector<double>{1.5, 2.25, 3.0, 0.0, 100.5, 0.5};
    Tensor real = torch::tensor(values, torch::kDouble).reshape({2, 3});
    if (complex(d)) {
        Tensor imag = torch::tensor(std::vector<double>{0.5, 1.0, -1.5, 2.0, 0.0, -0.25}, torch::kDouble).reshape({2, 3});
        return torch::complex(real, imag).to(dev, d);
    }
    return real.to(dev, d);
}

static torch::Scalar fill_value(torch::Dtype d) {
    if (d == torch::kBool) return torch::Scalar(true);
    if (floating(d) || complex(d)) return torch::Scalar(1.5);
    return torch::Scalar(static_cast<int64_t>(3));
}

static void element_type(const std::string &name, torch::Dtype d, torch::Device dev) {
    auto opts = torch::TensorOptions().dtype(d).device(dev);
    Tensor made = torch::full({2, 3}, fill_value(d), opts);
    show(name + " full", made);
    step(name + " zeros", [&] { return torch::zeros({3}, opts); });
    step(name + " ones", [&] { return torch::ones({3}, opts); });
    step(name + " arange", [&] { return torch::arange(torch::Scalar(static_cast<int64_t>(4)), opts); });
    Tensor x = from_host(d, dev);
    show(name + " from host", x);

    step(name + " add", [&] { return x.add(made); });
    step(name + " sub", [&] { return x.sub(made); });
    step(name + " mul", [&] { return x.mul(made); });
    step(name + " div", [&] { return x.div(made); });
    step(name + " add scalar", [&] { return x.add(torch::Scalar(static_cast<int64_t>(1))); });
    step(name + " neg", [&] { return x.neg(); });
    step(name + " abs", [&] { return x.abs(); });
    step(name + " eq", [&] { return x.eq(made); });

    step(name + " sum", [&] { return x.sum(); });
    step(name + " mean", [&] { return x.mean(); });
    step(name + " prod", [&] { return x.prod(); });
    step(name + " max", [&] { return x.max(); });
    step(name + " any", [&] { return x.any(); });

    step(name + " matmul", [&] { return x.matmul(made.transpose(0, 1)); });

    if (floating(d) || complex(d)) {
        Tensor w = from_host(d, dev).requires_grad_();
        Tensor sq;
        bool have = true;
        try {
            sq = w.mul(w);
        } catch (const std::exception &) {
            have = false;
        }
        if (!have) {
            std::printf("%s grad: error\n", name.c_str());
        } else {
            Tensor total = sq.sum();
            if (complex(d)) total = torch::view_as_real(total).sum();
            bool failed = false;
            try {
                total.backward();
            } catch (const std::exception &) {
                failed = true;
            }
            if (failed) {
                std::printf("%s grad: error\n", name.c_str());
            } else if (w.grad().defined()) {
                show(name + " grad", w.grad());
            } else {
                std::printf("%s grad: none\n", name.c_str());
            }
        }
    }

    Tensor host = x.to(torch::Device(torch::kCPU));
    show(name + " to cpu", host);
    Tensor back = host.to(dev);
    show(name + " back", back);
    try {
        std::printf("%s round trip equal: %s\n", name.c_str(), back.equal(x) ? "true" : "false");
    } catch (const std::exception &) {
        std::printf("%s round trip equal: error\n", name.c_str());
    }
    Tensor wide = x.to(torch::kDouble);
    show(name + " as Float64", wide);
    step(name + " from Float64", [&] { return wide.to(d); });
    step(name + " to Int32", [&] { return x.to(torch::kInt32); });
    step(name + " to Bool", [&] { return x.to(torch::kBool); });
    step(name + " to Float16 on cpu", [&] { return x.to(torch::Device(torch::kCPU), torch::kFloat16); });

    try {
        Tensor c = x.detach().to(torch::kCPU, torch::kLong).contiguous();
        std::string s;
        for (int64_t i = 0; i < c.numel(); i++) {
            if (i) s += " ";
            s += std::to_string(c.data_ptr<int64_t>()[i]);
        }
        std::printf("%s to_ints: %s\n", name.c_str(), s.c_str());
    } catch (const std::exception &) {
        std::printf("%s to_ints: error\n", name.c_str());
    }
    try {
        Tensor c = x.detach().to(torch::kCPU, torch::kBool).contiguous();
        std::string s;
        for (int64_t i = 0; i < c.numel(); i++) {
            if (i) s += " ";
            s += c.data_ptr<bool>()[i] ? "true" : "false";
        }
        std::printf("%s to_bools: %s\n", name.c_str(), s.c_str());
    } catch (const std::exception &) {
        std::printf("%s to_bools: error\n", name.c_str());
    }
    try {
        Tensor c = x.detach().to(torch::kCPU, torch::kFloat).contiguous();
        std::string s;
        for (int64_t i = 0; i < c.numel(); i++) {
            if (i) s += " ";
            s += std::to_string(bits(static_cast<double>(c.data_ptr<float>()[i])));
        }
        std::printf("%s to_float32s: %s\n", name.c_str(), s.c_str());
    } catch (const std::exception &) {
        std::printf("%s to_float32s: error\n", name.c_str());
    }
    if (!complex(d)) {
        try {
            torch::Scalar v = x.sum().item();
            int kind = v.isBoolean() ? 2 : (v.isFloatingPoint() ? 1 : 0);
            int64_t as_int = kind == 1 ? static_cast<int64_t>(v.toDouble()) : v.toLong();
            double as_float = kind == 1 ? v.toDouble() : static_cast<double>(v.toLong());
            std::printf("%s item: kind %d int %lld float %llu\n", name.c_str(), kind,
                        static_cast<long long>(as_int), static_cast<unsigned long long>(bits(as_float)));
        } catch (const std::exception &) {
            std::printf("%s item: error\n", name.c_str());
        }
    }
}

int main(int argc, char **argv) {
    torch::Device dev = iron_ref::device(argc, argv, 1);
    std::printf("device %s\n", dev.is_cuda() ? ("cuda:" + std::to_string(static_cast<int>(dev.index()))).c_str() : "cpu");
    element_type("Float32", torch::kFloat32, dev);
    element_type("Float64", torch::kFloat64, dev);
    element_type("Float16", torch::kFloat16, dev);
    element_type("BFloat16", torch::kBFloat16, dev);
    element_type("Int8", torch::kInt8, dev);
    element_type("Int16", torch::kInt16, dev);
    element_type("Int32", torch::kInt32, dev);
    element_type("Int64", torch::kInt64, dev);
    element_type("UInt8", torch::kUInt8, dev);
    element_type("Bool", torch::kBool, dev);
    element_type("Complex64", torch::kComplexFloat, dev);
    element_type("Complex128", torch::kComplexDouble, dev);
    return 0;
}
