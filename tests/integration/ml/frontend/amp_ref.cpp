// amp_ref.cpp -- the native C++ side of amp.iron (#2814): the same
// mixed-precision training through LibTorch's C++ API. PyTorch's
// GradScaler and autocast context manager exist only in Python
// (torch/amp/grad_scaler.py and torch/amp/autocast_mode.py of 2.15.0), so
// both are transcribed here, line by line from that source, on the ATen
// operators the Python calls.
#include "ref_cuda.h"

#include <ATen/autocast_mode.h>

#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <vector>

static uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    return b;
}

static void show(const std::string &label, const torch::Tensor &t) {
    std::string vals;
    torch::Tensor c = t.detach().to(torch::kCPU).to(torch::kDouble).contiguous();
    for (int64_t i = 0; i < c.numel(); i++) {
        if (i) vals += " ";
        vals += std::to_string(bits(c.data_ptr<double>()[i]));
    }
    std::printf("%s: dtype=%s%s values=[%s]\n", label.c_str(), c10::toString(t.scalar_type()),
                iron_ref::on(t).c_str(), vals.c_str());
}

template <typename M>
static void show_params(const std::string &label, M &m) {
    for (const auto &p : m->named_parameters()) show(label + " " + p.key(), p.value());
}

// torch.autocast(device_type, dtype): __enter__ and __exit__.
struct Autocast {
    c10::DeviceType device;
    bool prev_cache_enabled, prev;
    at::ScalarType prev_fastdtype;

    Autocast(c10::DeviceType device_type, at::ScalarType fast_dtype) : device(device_type) {
        bool enabled = true;
        bool cache_enabled = at::autocast::is_autocast_cache_enabled();
        prev_cache_enabled = at::autocast::is_autocast_cache_enabled();
        prev = at::autocast::is_autocast_enabled(device);
        prev_fastdtype = at::autocast::get_autocast_dtype(device);
        at::autocast::set_autocast_enabled(device, enabled);
        at::autocast::set_autocast_dtype(device, fast_dtype);
        at::autocast::increment_nesting();
        at::autocast::set_autocast_cache_enabled(cache_enabled);
    }

    ~Autocast() {
        if (at::autocast::decrement_nesting() == 0) at::autocast::clear_cache();
        at::autocast::set_autocast_enabled(device, prev);
        at::autocast::set_autocast_dtype(device, prev_fastdtype);
        at::autocast::set_autocast_cache_enabled(prev_cache_enabled);
    }
};

// torch.amp.GradScaler, for optimizers without _step_supports_amp_scaling
// (every optimizer of the C++ API).
struct GradScaler {
    enum Stage { READY, UNSCALED, STEPPED };
    struct OptimizerState {
        Stage stage = READY;
        std::map<std::string, torch::Tensor> found_inf_per_device;
    };

    torch::Device device;
    bool enabled;
    double init_scale, growth_factor, backoff_factor;
    int64_t growth_interval, init_growth_tracker = 0;
    torch::Tensor scale_, growth_tracker;
    std::map<torch::optim::Optimizer *, OptimizerState> per_optimizer_states;

    GradScaler(torch::Device device, double init_scale, double growth_factor,
               double backoff_factor, int64_t growth_interval, bool enabled)
        : device(device), enabled(enabled), init_scale(init_scale),
          growth_factor(growth_factor), backoff_factor(backoff_factor),
          growth_interval(growth_interval) {}

    void lazy_init_scale_growth_tracker(torch::Device dev) {
        TORCH_CHECK(!growth_tracker.defined(), "_growth_tracker initialized before _scale");
        scale_ = torch::full({}, init_scale, torch::TensorOptions().dtype(torch::kFloat32).device(dev));
        growth_tracker = torch::full({}, (double)init_growth_tracker,
                                     torch::TensorOptions().dtype(torch::kInt32).device(dev));
    }

    torch::Tensor scale(const torch::Tensor &outputs) {
        if (!enabled) return outputs;
        if (!scale_.defined()) lazy_init_scale_growth_tracker(outputs.device());
        return outputs * scale_.to(outputs.device(), /*non_blocking=*/true);
    }

    std::map<std::string, torch::Tensor> unscale_grads_(torch::optim::Optimizer &optimizer,
                                                        const torch::Tensor &inv_scale,
                                                        const torch::Tensor &found_inf,
                                                        bool allow_fp16) {
        // _MultiDeviceReplicator
        std::map<std::string, torch::Tensor> per_device_inv_scale, per_device_found_inf;
        auto get = [](std::map<std::string, torch::Tensor> &m, const torch::Tensor &master,
                      torch::Device d) {
            auto key = d.str();
            auto it = m.find(key);
            if (it == m.end())
                it = m.emplace(key, master.to(d, /*non_blocking=*/true, /*copy=*/true)).first;
            return it->second;
        };
        std::map<std::string, std::map<int, std::vector<torch::Tensor>>> per_device_and_dtype_grads;
        std::map<std::string, torch::Device> devices;
        torch::NoGradGuard no_grad;
        for (auto &group : optimizer.param_groups()) {
            for (auto &param : group.params()) {
                if (!param.grad().defined()) continue;
                if (!allow_fp16 && param.grad().scalar_type() == torch::kHalf)
                    throw c10::ValueError({__func__, __FILE__, uint32_t(__LINE__)},
                                          "Attempting to unscale FP16 gradients.");
                torch::Tensor to_unscale = param.grad();
                if (param.grad().is_sparse()) {
                    if (param.grad().scalar_type() == torch::kHalf)
                        param.mutable_grad() = param.grad().coalesce();
                    to_unscale = param.grad()._values();
                }
                auto key = to_unscale.device().str();
                devices.emplace(key, to_unscale.device());
                per_device_and_dtype_grads[key][(int)to_unscale.scalar_type()].push_back(to_unscale);
            }
        }
        for (auto &[key, per_dtype_grads] : per_device_and_dtype_grads) {
            for (auto &[dtype, grads] : per_dtype_grads) {
                torch::Tensor device_found_inf = get(per_device_found_inf, found_inf, devices.at(key));
                at::_amp_foreach_non_finite_check_and_unscale_(
                    grads, device_found_inf, get(per_device_inv_scale, inv_scale, devices.at(key)));
            }
        }
        return per_device_found_inf;
    }

    void unscale_(torch::optim::Optimizer &optimizer) {
        if (!enabled) return;
        TORCH_CHECK(scale_.defined(), "Attempted unscale_ but _scale is None.");
        auto &optimizer_state = per_optimizer_states[&optimizer];
        TORCH_CHECK(optimizer_state.stage != UNSCALED,
                    "unscale_() has already been called on this optimizer since the last update().");
        TORCH_CHECK(optimizer_state.stage != STEPPED, "unscale_() is being called after step().");
        auto inv_scale = scale_.to(torch::kDouble).reciprocal().to(torch::kFloat);
        auto found_inf = torch::full({}, 0.0, torch::TensorOptions().dtype(torch::kFloat32).device(scale_.device()));
        optimizer_state.found_inf_per_device = unscale_grads_(optimizer, inv_scale, found_inf, false);
        optimizer_state.stage = UNSCALED;
    }

    // The return of optimizer.step(), or whether it ran: true when it did.
    bool step(torch::optim::Optimizer &optimizer) {
        if (!enabled) {
            optimizer.step();
            return true;
        }
        TORCH_CHECK(scale_.defined(), "Attempted step but _scale is None.");
        auto &optimizer_state = per_optimizer_states[&optimizer];
        TORCH_CHECK(optimizer_state.stage != STEPPED, "step() has already been called since the last update().");
        if (optimizer_state.stage == READY) unscale_(optimizer);
        TORCH_CHECK(!optimizer_state.found_inf_per_device.empty(),
                    "No inf checks were recorded for this optimizer.");
        // _maybe_opt_step: sum(v.item() for v in ...), a Python float sum.
        double sum = 0;
        for (auto &[key, v] : optimizer_state.found_inf_per_device) sum += v.item<double>();
        bool stepped = false;
        if (!sum) {
            optimizer.step();
            stepped = true;
        }
        optimizer_state.stage = STEPPED;
        return stepped;
    }

    void update() {
        if (!enabled) return;
        TORCH_CHECK(scale_.defined(), "Attempted update but _scale is None.");
        std::vector<torch::Tensor> found_infs;
        for (auto &[opt, state] : per_optimizer_states)
            for (auto &[key, found_inf] : state.found_inf_per_device)
                found_infs.push_back(found_inf.to(scale_.device(), /*non_blocking=*/true));
        TORCH_CHECK(!found_infs.empty(), "No inf checks were recorded prior to update.");
        auto found_inf_combined = found_infs[0];
        for (size_t i = 1; i < found_infs.size(); i++) found_inf_combined += found_infs[i];
        at::_amp_update_scale_(scale_, growth_tracker, found_inf_combined, growth_factor,
                               backoff_factor, growth_interval);
        per_optimizer_states.clear();
    }

    double get_scale() const {
        if (!enabled) return 1.0;
        return scale_.defined() ? scale_.item<double>() : init_scale;
    }

    int64_t get_growth_tracker() const {
        return growth_tracker.defined() ? growth_tracker.item<int64_t>() : init_growth_tracker;
    }

    // state_dict and load_state_dict, the dict as a map of doubles.
    std::map<std::string, double> state_dict() const {
        if (!enabled) return {};
        return {{"scale", get_scale()},
                {"growth_factor", growth_factor},
                {"backoff_factor", backoff_factor},
                {"growth_interval", (double)growth_interval},
                {"_growth_tracker", (double)get_growth_tracker()}};
    }

    void load_state_dict(const std::map<std::string, double> &state) {
        if (!enabled) return;
        TORCH_CHECK(!state.empty(), "The source state dict is empty, possibly because it was saved "
                                    "from a disabled instance of GradScaler.");
        init_scale = state.at("scale");
        if (scale_.defined()) scale_.fill_(state.at("scale"));
        growth_factor = state.at("growth_factor");
        backoff_factor = state.at("backoff_factor");
        growth_interval = (int64_t)state.at("growth_interval");
        init_growth_tracker = (int64_t)state.at("_growth_tracker");
        if (growth_tracker.defined()) growth_tracker.fill_(init_growth_tracker);
    }
};

static void show_scaler(const std::string &label, const GradScaler &s) {
    std::printf("%s: scale %llu tracker %lld\n", label.c_str(),
                (unsigned long long)bits(s.get_scale()), (long long)s.get_growth_tracker());
}

static torch::nn::Sequential model(torch::Device device) {
    torch::nn::Sequential seq;
    seq->push_back(torch::nn::Linear(4, 8));
    seq->push_back(torch::nn::ReLU());
    seq->push_back(torch::nn::Linear(8, 2));
    seq->to(device);
    return seq;
}

static torch::Tensor forward(torch::nn::Sequential &net, const torch::Tensor &x,
                             const torch::Tensor &t, torch::Device device, at::ScalarType dtype) {
    Autocast region(device.type(), dtype);
    return torch::mse_loss(net->forward(x), t);
}

static void train_step(const std::string &label, torch::nn::Sequential &net,
                       torch::optim::Optimizer &opt, GradScaler &s, const torch::Tensor &x,
                       const torch::Tensor &t, torch::Device device, at::ScalarType dtype) {
    opt.zero_grad();
    auto loss = forward(net, x, t, device, dtype);
    s.scale(loss).backward();
    s.unscale_(opt);
    double norm = torch::nn::utils::clip_grad_norm_(net->parameters(), 1.0, 2.0);
    bool stepped = s.step(opt);
    s.update();
    show(label + " loss", loss);
    std::printf("%s norm %llu stepped %s\n", label.c_str(), (unsigned long long)bits(norm),
                stepped ? "true" : "false");
    show_scaler(label + " scaler", s);
}

int main(int argc, char **argv) {
    // `cuda` is cuda:0, `cuda:N` that device, nothing the CPU.
    torch::Device device = iron_ref::device(argc, argv, 1);
    if (device.is_cuda() && !device.has_index()) device = torch::Device(torch::kCUDA, 0);
    torch::set_num_threads(1);

    torch::manual_seed(0);
    auto net = model(device);
    auto x = torch::randn({16, 4}).to(device);
    auto t = torch::randn({16, 2}).to(device);
    auto holes = torch::zeros({16, 4});
    holes[0][0] = std::numeric_limits<float>::infinity();
    auto x_inf = x + holes.to(device);
    torch::optim::Adam opt(net->parameters(), torch::optim::AdamOptions(0.01));
    GradScaler s(device, 65536.0, 2.0, 0.5, 2, true);
    for (int i = 0; i < 7; i++)
        train_step("float16 " + std::to_string(i), net, opt, s, i == 3 ? x_inf : x, t, device,
                   torch::kHalf);
    show_params("float16 trained", net);

    auto state = s.state_dict();
    GradScaler resumed(device, 65536.0, 2.0, 0.5, 2000, true);
    resumed.load_state_dict(state);
    show_scaler("resumed", resumed);
    std::printf("resumed growth %llu backoff %llu interval %lld\n",
                (unsigned long long)bits(resumed.growth_factor),
                (unsigned long long)bits(resumed.backoff_factor), (long long)resumed.growth_interval);
    for (int i = 0; i < 2; i++)
        train_step("resumed " + std::to_string(i), net, opt, resumed, x, t, device, torch::kHalf);
    show_params("resumed trained", net);

    torch::manual_seed(1);
    auto net2 = model(device);
    torch::optim::SGD opt2(net2->parameters(), torch::optim::SGDOptions(0.05).momentum(0.9));
    GradScaler pass(device, 65536.0, 2.0, 0.5, 2000, false);
    for (int i = 0; i < 4; i++)
        train_step("bfloat16 " + std::to_string(i), net2, opt2, pass, x, t, device, torch::kBFloat16);
    show_params("bfloat16 trained", net2);
    return 0;
}
