// iron_ml_data.cpp -- torch::data behind the ml module's samplers and the
// MNIST reader (stdlib/ml_data.iron). The samplers are upstream's own
// classes, so the order they draw, and the archive they write, are
// upstream's. The data loader itself is Iron code: its workers are Iron
// tasks, and nothing here runs on them except the dataset's own calls.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

using namespace iron_ml;

struct IronMlSampler {
    std::atomic<int64_t> refs{1};
    int32_t kind = 0;
    std::unique_ptr<torch::data::samplers::Sampler<>> sampler;
};

namespace {

void require(IronMlSampler *s) {
    if (!s || !s->sampler) throw ArgumentError{"the sampler is not a sampler"};
}

}  // namespace

extern "C" {

IronMlStatus iron_ml_sampler_new(int32_t kind, int64_t size, int64_t replicas, int64_t rank,
                                 int32_t allow_duplicates, IronMlSampler **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlSampler> made;
    IronMlStatus st = checked(message, [&] {
        namespace s = torch::data::samplers;
        if (!out) throw ArgumentError{"no output slot"};
        if (size < 0) throw ArgumentError{"the size must not be negative"};
        if (kind == IRON_ML_SAMPLER_DISTRIBUTED_RANDOM || kind == IRON_ML_SAMPLER_DISTRIBUTED_SEQUENTIAL) {
            if (replicas <= 0) throw ArgumentError{"the number of replicas must be positive"};
            if (rank < 0 || rank >= replicas) throw ArgumentError{"the rank must be below the number of replicas"};
        }
        made.reset(new IronMlSampler());
        made->kind = kind;
        auto n = static_cast<size_t>(size);
        switch (kind) {
            case IRON_ML_SAMPLER_SEQUENTIAL:
                made->sampler = std::make_unique<s::SequentialSampler>(n);
                break;
            case IRON_ML_SAMPLER_RANDOM:
                made->sampler = std::make_unique<s::RandomSampler>(size);
                break;
            case IRON_ML_SAMPLER_DISTRIBUTED_RANDOM:
                made->sampler = std::make_unique<s::DistributedRandomSampler>(
                    n, static_cast<size_t>(replicas), static_cast<size_t>(rank), allow_duplicates != 0);
                break;
            case IRON_ML_SAMPLER_DISTRIBUTED_SEQUENTIAL:
                made->sampler = std::make_unique<s::DistributedSequentialSampler>(
                    n, static_cast<size_t>(replicas), static_cast<size_t>(rank), allow_duplicates != 0);
                break;
            default:
                throw ArgumentError{"unknown sampler kind"};
        }
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_sampler_release(IronMlSampler *s) {
    if (s && s->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete s;
}

IronMlStatus iron_ml_sampler_reset(IronMlSampler *s, int32_t has_size, int64_t size, char **message) {
    return checked(message, [&] {
        require(s);
        if (has_size && size < 0) throw ArgumentError{"the size must not be negative"};
        std::optional<size_t> n;
        if (has_size) n = static_cast<size_t>(size);
        s->sampler->reset(n);
    });
}

IronMlStatus iron_ml_sampler_next(IronMlSampler *s, int64_t batch_size, int64_t *out, int64_t cap,
                                  int64_t *count, char **message) {
    if (count) *count = 0;
    std::vector<size_t> got;
    IronMlStatus st = checked(message, [&] {
        require(s);
        if (!count) throw ArgumentError{"no output slot"};
        if (batch_size <= 0) throw ArgumentError{"the batch size must be positive"};
        check_buffer(out, cap);
        auto next = s->sampler->next(static_cast<size_t>(batch_size));
        if (next) got = std::move(*next);
        if (static_cast<int64_t>(got.size()) > cap) throw ArgumentError{"the sampler returned more than a batch"};
    });
    if (st == IRON_ML_OK) {
        for (size_t i = 0; i < got.size(); i++) out[i] = static_cast<int64_t>(got[i]);
        *count = static_cast<int64_t>(got.size());
    }
    return st;
}

IronMlStatus iron_ml_sampler_set_epoch(IronMlSampler *s, int64_t epoch, char **message) {
    return checked(message, [&] {
        require(s);
        if (epoch < 0) throw ArgumentError{"the epoch must not be negative"};
        auto *d = dynamic_cast<torch::data::samplers::DistributedSampler<> *>(s->sampler.get());
        if (!d) throw ArgumentError{"only a distributed sampler has epochs"};
        d->set_epoch(static_cast<size_t>(epoch));
    });
}

IronMlStatus iron_ml_sampler_save(IronMlSampler *s, IronMlOutputArchive *a, char **message) {
    return checked(message, [&] {
        require(s);
        if (!a) throw ArgumentError{"the archive is not an archive"};
        s->sampler->save(a->archive);
    });
}

IronMlStatus iron_ml_sampler_load(IronMlSampler *s, IronMlInputArchive *a, char **message) {
    return checked(message, [&] {
        require(s);
        if (!a) throw ArgumentError{"the archive is not an archive"};
        s->sampler->load(a->archive);
    });
}

IronMlStatus iron_ml_mnist_load(const char *root, int64_t root_len, int32_t train, IronMlTensor **images,
                                IronMlTensor **targets, char **message) {
    if (images) *images = nullptr;
    if (targets) *targets = nullptr;
    at::Tensor im, tg;
    IronMlStatus st = checked(message, [&] {
        if (!images || !targets) throw ArgumentError{"no output slot"};
        using M = torch::data::datasets::MNIST;
        check_buffer(root, root_len);
        M mnist(std::string(root, static_cast<size_t>(root_len)), train ? M::Mode::kTrain : M::Mode::kTest);
        im = mnist.images();
        tg = mnist.targets();
    });
    if (st == IRON_ML_OK) {
        *images = new_handle(std::move(im));
        *targets = new_handle(std::move(tg));
    }
    return st;
}

}  // extern "C"
