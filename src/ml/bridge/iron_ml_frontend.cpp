// iron_ml_frontend.cpp -- the C++ frontend adapters of the ml bridge:
// autograd beyond the operators (stdlib/ml_autograd.iron) and archives
// (stdlib/ml_serialize.iron). The C declarations are in iron_ml_abi.h;
// every fallible entry runs through `checked` like the rest of the bridge.

#include "iron_ml_bridge_internal.h"
#include "iron_ml_module_internal.h"

#include <ATen/Parallel.h>
#include <ATen/autocast_mode.h>
#include <ATen/detail/CUDAHooksInterface.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// An autocast region (upstream torch.autocast): the state it replaced on
// its thread, restored when it ends.
struct IronMlAutocast {
    c10::DeviceType device;
    bool was_enabled;
    c10::ScalarType was_dtype;
    bool was_cache_enabled;
};

struct IronMlGuard {
    std::thread::id thread;
    int32_t kind;
    // One of these is set, by kind.
    std::unique_ptr<torch::AutoGradMode> grad;
    std::unique_ptr<c10::InferenceMode> inference;
    std::unique_ptr<torch::autograd::DetectAnomalyGuard> anomaly;
    std::unique_ptr<IronMlAutocast> autocast;
};

namespace iron_ml {
namespace {

std::string key_of(const char *key, int64_t len) {
    check_buffer(key, len);
    if (len == 0) throw ArgumentError{"an archive key is empty"};
    return std::string(key, static_cast<size_t>(len));
}

std::string path_of(const char *path, int64_t len) {
    check_buffer(path, len);
    if (len == 0) throw ArgumentError{"the path is empty"};
    return std::string(path, static_cast<size_t>(len));
}

// ── Writing an archive file ─────────────────────────────────────────────────
//
// LibTorch's own save_to(filename) ends the process when a write fails (a
// full disk, a quota): its stream writer throws while the first exception
// is still unwinding. So the bridge gives LibTorch a writer that cannot
// fail and does the file work itself: the bytes go to a new temporary file
// beside the target, every write is checked, the file is flushed to the
// disk and renamed over the target. A failed save is an error, leaves no
// partial file, and leaves a checkpoint that was already at the path as it
// was. A file protected against writing is refused. A target that exists
// and is not a regular file (a device, a pipe) is written in place, and so
// is a target in a directory where no temporary file can be made; the
// writes are checked there too, but a failed one leaves a partial file.
class ArchiveFile {
  public:
    explicit ArchiveFile(const std::string &path) : target_(path) {
        std::string real = path;
#if !defined(_WIN32)
        struct stat st;
        bool exists = ::stat(path.c_str(), &st) == 0;
        if (exists && S_ISDIR(st.st_mode)) fail_with("it is a directory");
        if (exists && !S_ISREG(st.st_mode)) in_place_ = true;
        // A link that names no file yet: the file is made through it.
        struct stat link;
        if (!exists && ::lstat(path.c_str(), &link) == 0 && S_ISLNK(link.st_mode)) in_place_ = true;
        if (exists && S_ISREG(st.st_mode)) {
            // Renaming over a file needs only the directory, so a file
            // protected against writing is refused here, as a write to
            // it would be.
            if (::access(path.c_str(), W_OK) != 0) fail_with(std::strerror(errno));
            had_mode_ = true;
            mode_ = st.st_mode & 07777;
            // A link to a file is followed: the file it names is replaced.
            if (char *resolved = ::realpath(path.c_str(), nullptr)) {
                real = resolved;
                std::free(resolved);
            } else {
                in_place_ = true;
            }
        }
#endif
        final_ = real;
        if (!in_place_) open_temporary();
        if (in_place_) {
            name_ = real;
            file_ = std::fopen(name_.c_str(), "wb");
            if (!file_) fail_with(std::strerror(errno));
        }
    }

    ArchiveFile(const ArchiveFile &) = delete;
    ArchiveFile &operator=(const ArchiveFile &) = delete;

    ~ArchiveFile() {
        if (file_) std::fclose(file_);
        if (!committed_ && !in_place_ && !name_.empty()) std::remove(name_.c_str());
    }

    // LibTorch's writer: it always reports every byte written, and the
    // first failure is kept for commit. Without data it asks for n bytes
    // to be skipped, which are written as zeros.
    size_t write(const void *data, size_t n) {
        if (error_ != 0 || n == 0) return n;
        if (data) {
            if (std::fwrite(data, 1, n, file_) != n) error_ = errno ? errno : EIO;
            return n;
        }
        static const char zeros[4096] = {};
        for (size_t left = n; left > 0 && error_ == 0;) {
            size_t part = std::min(left, sizeof zeros);
            if (std::fwrite(zeros, 1, part, file_) != part) error_ = errno ? errno : EIO;
            left -= part;
        }
        return n;
    }

    std::function<size_t(const void *, size_t)> writer() {
        return [this](const void *data, size_t n) { return write(data, n); };
    }

    void commit() {
        if (error_ == 0 && std::fflush(file_) != 0) error_ = errno ? errno : EIO;
#if !defined(_WIN32)
        if (error_ == 0 && !synchronize(fileno(file_))) error_ = errno;
        if (error_ == 0 && had_mode_ && !in_place_) (void)::fchmod(fileno(file_), mode_);
#endif
        int closed = std::fclose(file_);
        file_ = nullptr;
        if (error_ == 0 && closed != 0) error_ = errno ? errno : EIO;
        if (error_ != 0) fail_with(std::strerror(error_));
        if (!in_place_) {
            if (std::rename(name_.c_str(), final_.c_str()) != 0) fail_with(std::strerror(errno));
#if !defined(_WIN32)
            // The new name is on the disk once its directory is.
            std::string dir = final_;
            size_t slash = dir.find_last_of('/');
            dir = slash == std::string::npos ? std::string(".") : slash == 0 ? std::string("/") : dir.substr(0, slash);
            int fd = ::open(dir.c_str(), O_RDONLY);
            if (fd >= 0) {
                (void)::fsync(fd);
                ::close(fd);
            }
#endif
        }
        committed_ = true;
    }

  private:
    // The temporary file beside the target, made new (never one another
    // process is writing). Where one cannot be made there (a directory
    // this process may not write to, a name too long for the suffix) the
    // target is written in place, as LibTorch does it.
    void open_temporary() {
#if defined(_WIN32)
        in_place_ = true;
#else
        static std::atomic<uint64_t> serial{0};
        for (int attempt = 0; attempt < 100; attempt++) {
            name_ = final_ + ".tmp." + std::to_string(static_cast<long>(::getpid())) + "." +
                    std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
            int fd = ::open(name_.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
            if (fd >= 0) {
                file_ = ::fdopen(fd, "wb");
                if (!file_) {
                    int e = errno;
                    ::close(fd);
                    std::remove(name_.c_str());
                    name_.clear();
                    fail_with(std::strerror(e));
                }
                return;
            }
            if (errno == EEXIST) continue;
            if (errno == EACCES || errno == EPERM || errno == EROFS || errno == ENAMETOOLONG) {
                name_.clear();
                in_place_ = true;
                return;
            }
            int e = errno;
            name_.clear();
            fail_with(std::strerror(e));
        }
        name_.clear();
        fail_with("no temporary file name is free");
#endif
    }

#if !defined(_WIN32)
    // The file's bytes on the disk. A device or a pipe has nothing to
    // synchronize.
    static bool synchronize(int fd) {
#if defined(F_FULLFSYNC)
        if (::fcntl(fd, F_FULLFSYNC) == 0) return true;
#endif
        if (::fsync(fd) == 0) return true;
        return errno == EINVAL || errno == EROFS || errno == ENOTSUP || errno == ENOTTY || errno == EBADF;
    }
#endif

    [[noreturn]] void fail_with(const char *why) {
        TORCH_CHECK(false, "cannot write ", target_, ": ", why);
        std::abort();
    }

    std::string target_;
    std::string final_;
    std::string name_;
    std::FILE *file_ = nullptr;
    int error_ = 0;
    bool in_place_ = false;
    bool committed_ = false;
    bool had_mode_ = false;
    unsigned mode_ = 0;
};

// ── Checking an archive file ────────────────────────────────────────────────
//
// An archive is a zip file whose directory holds the CRC-32 of every
// record. LibTorch's reader is built without the check, so a checkpoint
// with damaged tensor bytes loads as other numbers. The bridge checks the
// stored records (tensors and pickles are stored, not compressed) before
// LibTorch reads the file. A file it cannot follow is left to LibTorch,
// which reports what is wrong with it; a record whose directory entry has
// no checksum (written with checksums off) is not checked.

uint32_t crc32_update(uint32_t crc, const unsigned char *data, size_t n) {
    static const auto table = [] {
        std::array<std::array<uint32_t, 256>, 8> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[0][i] = c;
        }
        for (uint32_t i = 0; i < 256; i++)
            for (int k = 1; k < 8; k++) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
        return t;
    }();
    crc = ~crc;
    while (n >= 8) {
        uint32_t a = crc ^ (static_cast<uint32_t>(data[0]) | static_cast<uint32_t>(data[1]) << 8 |
                            static_cast<uint32_t>(data[2]) << 16 | static_cast<uint32_t>(data[3]) << 24);
        crc = table[7][a & 0xFF] ^ table[6][(a >> 8) & 0xFF] ^ table[5][(a >> 16) & 0xFF] ^ table[4][a >> 24] ^
              table[3][data[4]] ^ table[2][data[5]] ^ table[1][data[6]] ^ table[0][data[7]];
        data += 8;
        n -= 8;
    }
    while (n-- > 0) crc = table[0][(crc ^ *data++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint64_t le(const unsigned char *p, int bytes) {
    uint64_t v = 0;
    for (int i = bytes - 1; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

bool seek_to(std::FILE *f, uint64_t offset) {
#if defined(_WIN32)
    return _fseeki64(f, static_cast<long long>(offset), SEEK_SET) == 0;
#else
    return ::fseeko(f, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

bool read_at(std::FILE *f, uint64_t offset, unsigned char *out, size_t n) {
    return seek_to(f, offset) && std::fread(out, 1, n, f) == n;
}

void verify_archive_checksums(const std::string &path) {
    std::FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return;
    struct Close {
        std::FILE *f;
        ~Close() { std::fclose(f); }
    } close{f};
#if defined(_WIN32)
    if (_fseeki64(f, 0, SEEK_END) != 0) return;
    long long end = _ftelli64(f);
#else
    if (::fseeko(f, 0, SEEK_END) != 0) return;
    off_t end = ::ftello(f);
#endif
    if (end < 22) return;
    uint64_t size = static_cast<uint64_t>(end);

    // The end record: in the last 64 KiB + 22 bytes.
    size_t tail_n = static_cast<size_t>(std::min<uint64_t>(size, 65535 + 22));
    std::vector<unsigned char> tail(tail_n);
    if (!read_at(f, size - tail_n, tail.data(), tail_n)) return;
    int64_t at = -1;
    for (int64_t i = static_cast<int64_t>(tail_n) - 22; i >= 0; i--) {
        if (le(&tail[static_cast<size_t>(i)], 4) == 0x06054b50u) {
            at = i;
            break;
        }
    }
    if (at < 0) return;
    const unsigned char *eocd = &tail[static_cast<size_t>(at)];
    uint64_t eocd_offset = size - tail_n + static_cast<uint64_t>(at);
    uint64_t entries = le(eocd + 10, 2);
    uint64_t dir_size = le(eocd + 12, 4);
    uint64_t dir_offset = le(eocd + 16, 4);
    if (entries == 0xFFFFu || dir_size == 0xFFFFFFFFu || dir_offset == 0xFFFFFFFFu) {
        // Zip64: the locator sits just before the end record.
        unsigned char loc[20];
        if (eocd_offset < 20 || !read_at(f, eocd_offset - 20, loc, 20) || le(loc, 4) != 0x07064b50u) return;
        unsigned char rec[56];
        if (!read_at(f, le(loc + 8, 8), rec, 56) || le(rec, 4) != 0x06064b50u) return;
        entries = le(rec + 32, 8);
        dir_size = le(rec + 40, 8);
        dir_offset = le(rec + 48, 8);
    }
    if (dir_offset > size || dir_size > size - dir_offset || dir_size > (uint64_t{1} << 31)) return;
    std::vector<unsigned char> dir(static_cast<size_t>(dir_size));
    if (dir_size > 0 && !read_at(f, dir_offset, dir.data(), dir.size())) return;

    std::vector<unsigned char> buffer(1 << 20);
    size_t pos = 0;
    // The records of an archive do not overlap, so no more bytes are
    // checked than the file has: entries that all name one record would
    // otherwise be read again and again.
    uint64_t checked_bytes = 0;
    for (uint64_t e = 0; e < entries; e++) {
        if (pos + 46 > dir.size() || le(&dir[pos], 4) != 0x02014b50u) return;
        const unsigned char *h = &dir[pos];
        uint64_t method = le(h + 10, 2);
        uint32_t stored_crc = static_cast<uint32_t>(le(h + 16, 4));
        uint64_t packed = le(h + 20, 4);
        uint64_t unpacked = le(h + 24, 4);
        size_t name_n = static_cast<size_t>(le(h + 28, 2));
        size_t extra_n = static_cast<size_t>(le(h + 30, 2));
        size_t comment_n = static_cast<size_t>(le(h + 32, 2));
        uint64_t local = le(h + 42, 4);
        if (pos + 46 + name_n + extra_n + comment_n > dir.size()) return;
        std::string name(reinterpret_cast<const char *>(h + 46), name_n);
        // Zip64 sizes and offset: the extra field 0x0001 holds those that
        // are all ones above, in this order.
        const unsigned char *x = h + 46 + name_n;
        const unsigned char *x_end = x + extra_n;
        while (x + 4 <= x_end) {
            uint64_t id = le(x, 2);
            size_t n = static_cast<size_t>(le(x + 2, 2));
            if (n > static_cast<size_t>(x_end - x) - 4) break;
            if (id == 0x0001) {
                const unsigned char *v = x + 4;
                const unsigned char *v_end = v + n;
                if (unpacked == 0xFFFFFFFFu && v + 8 <= v_end) { unpacked = le(v, 8); v += 8; }
                if (packed == 0xFFFFFFFFu && v + 8 <= v_end) { packed = le(v, 8); v += 8; }
                if (local == 0xFFFFFFFFu && v + 8 <= v_end) { local = le(v, 8); v += 8; }
            }
            x += 4 + n;
        }
        pos += 46 + name_n + extra_n + comment_n;
        // Stored records only; a compressed one (source text) is read by
        // LibTorch's inflater, which fails on damaged input.
        if (method != 0 || packed != unpacked || (stored_crc == 0 && unpacked > 0)) continue;
        unsigned char lh[30];
        if (!read_at(f, local, lh, 30) || le(lh, 4) != 0x04034b50u) return;
        uint64_t data = local + 30 + le(lh + 26, 2) + le(lh + 28, 2);
        if (data > size || unpacked > size - data) return;
        if (unpacked > size - checked_bytes) return;
        checked_bytes += unpacked;
        if (!seek_to(f, data)) return;
        uint32_t crc = 0;
        uint64_t left = unpacked;
        while (left > 0) {
            size_t n = static_cast<size_t>(std::min<uint64_t>(left, buffer.size()));
            if (std::fread(buffer.data(), 1, n, f) != n) return;
            crc = crc32_update(crc, buffer.data(), n);
            left -= n;
        }
        if (crc != stored_crc) {
            char found[16], expected[16];
            std::snprintf(found, sizeof found, "%08x", crc);
            std::snprintf(expected, sizeof expected, "%08x", stored_crc);
            for (char &c : name)
                if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E) c = '?';
            TORCH_CHECK(false, "the archive ", path, " is damaged: the record ", name, " has the checksum ", found,
                        ", and the archive says ", expected);
        }
    }
}

std::optional<c10::Device> load_device(int32_t type, int64_t index) {
    if (type < 0) return std::nullopt;
    return device_of(type, index);
}

const IronMlTensor *require(const IronMlTensor *t, const char *what) {
    if (!t) throw ArgumentError{std::string(what) + " is not a tensor"};
    return t;
}

template <typename A>
A *require_archive(A *a) {
    if (!a) throw ArgumentError{"the archive is not an archive"};
    return a;
}

std::optional<bool> retain_of(int32_t v) {
    if (v < 0) return std::nullopt;
    return v != 0;
}

}  // namespace

std::string archive_path(const char *path, int64_t len) { return path_of(path, len); }

void check_archive_file(const std::string &path) { verify_archive_checksums(path); }

void write_archive_file(const std::string &path, const std::function<void(const ArchiveWriter &)> &write) {
    ArchiveFile file(path);
    write(file.writer());
    file.commit();
}

}  // namespace iron_ml

using namespace iron_ml;

extern "C" {

// ── Autograd ────────────────────────────────────────────────────────────────

IronMlStatus iron_ml_tensor_backward_with(const IronMlTensor *t, const IronMlTensor *gradient,
                                          int32_t retain_graph, int32_t create_graph,
                                          IronMlTensor *const *inputs, int64_t n,
                                          char **message) {
    return checked(message, [&] {
        require(t, "the receiver");
        at::Tensor g = gradient ? gradient->tensor : at::Tensor();
        std::vector<at::Tensor> in = tensor_list(inputs, n);
        t->tensor.backward(g, retain_of(retain_graph), create_graph != 0,
                           in.empty() ? std::nullopt
                                      : std::optional<at::TensorList>(at::TensorList(in)));
    });
}

IronMlStatus iron_ml_tensor_set_grad(const IronMlTensor *t, const IronMlTensor *g,
                                     char **message) {
    return checked(message, [&] {
        require(t, "the receiver");
        at::Tensor &self = const_cast<IronMlTensor *>(t)->tensor;
        if (!self.defined()) throw ArgumentError{"the tensor is undefined"};
        self.mutable_grad() = g ? g->tensor : at::Tensor();
    });
}

char *iron_ml_tensor_grad_fn_name(const IronMlTensor *t) {
    try {
        if (!t || !t->tensor.defined()) return nullptr;
        const auto &fn = t->tensor.grad_fn();
        if (!fn) return nullptr;
        return copy_message(fn->name());
    } catch (...) {
        return nullptr;
    }
}

IronMlStatus iron_ml_autograd_grad(IronMlTensor *const *outputs, int64_t n_out,
                                   IronMlTensor *const *inputs, int64_t n_in,
                                   IronMlTensor *const *grad_outputs, int64_t n_go,
                                   int32_t retain_graph, int32_t create_graph,
                                   int32_t allow_unused, IronMlTensor ***out, char **message) {
    int64_t count = 0;
    IronMlStatus st = produce_list(out, &count, message, [&] {
        std::vector<at::Tensor> outs = tensor_list(outputs, n_out);
        std::vector<at::Tensor> ins = tensor_list(inputs, n_in);
        if (n_go < 0 || (n_go > 0 && !grad_outputs)) throw ArgumentError{"no gradients given"};
        std::vector<at::Tensor> gos;
        for (int64_t i = 0; i < n_go; i++)
            gos.push_back(grad_outputs[i] ? grad_outputs[i]->tensor : at::Tensor());
        return torch::autograd::grad(outs, ins, gos, retain_of(retain_graph), create_graph != 0,
                                     allow_unused != 0);
    });
    // produce_list makes a handle per element; an unused input's undefined
    // gradient becomes NULL.
    if (st == IRON_ML_OK) {
        for (int64_t i = 0; i < count; i++) {
            IronMlTensor *h = (*out)[i];
            if (h && !h->tensor.defined()) {
                delete_handle(h);
                (*out)[i] = nullptr;
            }
        }
    }
    return st;
}

int32_t iron_ml_grad_mode_enabled(void) { return at::GradMode::is_enabled() ? 1 : 0; }

void iron_ml_grad_mode_set(int32_t on) { at::GradMode::set_enabled(on != 0); }

int32_t iron_ml_inference_mode_enabled(void) { return c10::InferenceMode::is_enabled() ? 1 : 0; }

int32_t iron_ml_anomaly_mode_enabled(void) {
    return torch::autograd::AnomalyMode::is_enabled() ? 1 : 0;
}

void iron_ml_anomaly_mode_set(int32_t on, int32_t check_nan) {
    torch::autograd::AnomalyMode::set_enabled(on != 0, check_nan != 0);
}

IronMlGuard *iron_ml_guard_new(int32_t kind, int32_t on) {
    try {
        auto g = std::make_unique<IronMlGuard>();
        g->thread = std::this_thread::get_id();
        g->kind = kind;
        switch (kind) {
            case IRON_ML_GUARD_GRAD: g->grad = std::make_unique<torch::AutoGradMode>(on != 0); break;
            case IRON_ML_GUARD_INFERENCE: g->inference = std::make_unique<c10::InferenceMode>(on != 0); break;
            case IRON_ML_GUARD_ANOMALY:
                g->anomaly = std::make_unique<torch::autograd::DetectAnomalyGuard>(on != 0);
                break;
            default: return nullptr;
        }
        return g.release();
    } catch (...) {
        return nullptr;
    }
}

void iron_ml_guard_release(IronMlGuard *g) {
    if (!g) return;
    if (g->thread != std::this_thread::get_id()) {
        // The modes belong to the thread that made the guard: restoring
        // them here would change this thread's. The guard objects are
        // dropped without running their destructors.
        (void)g->grad.release();
        (void)g->inference.release();
        (void)g->anomaly.release();
    } else if (g->autocast) {
        try {
            if (at::autocast::decrement_nesting() == 0) at::autocast::clear_cache();
            at::autocast::set_autocast_enabled(g->autocast->device, g->autocast->was_enabled);
            at::autocast::set_autocast_dtype(g->autocast->device, g->autocast->was_dtype);
            at::autocast::set_autocast_cache_enabled(g->autocast->was_cache_enabled);
        } catch (...) {
        }
    }
    delete g;
}

// ── Archives ────────────────────────────────────────────────────────────────

IronMlStatus iron_ml_output_archive_new(IronMlOutputArchive **out, char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlOutputArchive> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        made = std::make_unique<IronMlOutputArchive>();
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_output_archive_release(IronMlOutputArchive *a) {
    if (a && a->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete a;
}

IronMlStatus iron_ml_output_archive_write_tensor(IronMlOutputArchive *a, const char *key,
                                                 int64_t key_len, const IronMlTensor *t,
                                                 int32_t is_buffer, char **message) {
    return checked(message, [&] {
        require_archive(a);
        std::string k = key_of(key, key_len);
        require(t, "the value");
        a->archive.write(k, t->tensor, is_buffer != 0);
    });
}

IronMlStatus iron_ml_output_archive_write_archive(IronMlOutputArchive *a, const char *key,
                                                  int64_t key_len, IronMlOutputArchive *child,
                                                  char **message) {
    return checked(message, [&] {
        require_archive(a);
        require_archive(child);
        if (a == child) throw ArgumentError{"an archive cannot hold itself"};
        a->archive.write(key_of(key, key_len), child->archive);
    });
}

IronMlStatus iron_ml_output_archive_write_value(IronMlOutputArchive *a, const char *key,
                                                int64_t key_len, int32_t kind, int64_t i,
                                                double f, const char *s, int64_t s_len,
                                                char **message) {
    return checked(message, [&] {
        require_archive(a);
        std::string k = key_of(key, key_len);
        switch (kind) {
            case IRON_ML_VALUE_INT: a->archive.write(k, c10::IValue(i)); break;
            case IRON_ML_VALUE_FLOAT: a->archive.write(k, c10::IValue(f)); break;
            case IRON_ML_VALUE_BOOL: a->archive.write(k, c10::IValue(i != 0)); break;
            case IRON_ML_VALUE_STRING:
                check_buffer(s, s_len);
                a->archive.write(k, c10::IValue(std::string(s ? s : "", static_cast<size_t>(s_len))));
                break;
            default: throw ArgumentError{"unknown value kind " + std::to_string(kind)};
        }
    });
}

IronMlStatus iron_ml_output_archive_save_to(IronMlOutputArchive *a, const char *path,
                                            int64_t path_len, char **message) {
    return checked(message, [&] {
        require_archive(a);
        ArchiveFile file(path_of(path, path_len));
        a->archive.save_to(file.writer());
        file.commit();
    });
}

IronMlStatus iron_ml_input_archive_load(const char *path, int64_t path_len, int32_t device_type,
                                        int64_t device_index, IronMlInputArchive **out,
                                        char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlInputArchive> made;
    IronMlStatus st = checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        std::string p = path_of(path, path_len);
        auto device = load_device(device_type, device_index);
        verify_archive_checksums(p);
        made = std::make_unique<IronMlInputArchive>();
        made->archive.load_from(p, device);
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

void iron_ml_input_archive_release(IronMlInputArchive *a) {
    if (a && a->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete a;
}

IronMlStatus iron_ml_input_archive_keys(IronMlInputArchive *a, char **keys, char **message) {
    if (keys) *keys = nullptr;
    std::string joined;
    IronMlStatus st = checked(message, [&] {
        require_archive(a);
        if (!keys) throw ArgumentError{"no output slot"};
        for (const auto &k : a->archive.keys()) {
            joined += k;
            joined += '\n';
        }
    });
    if (st == IRON_ML_OK) *keys = copy_message(joined);
    return st;
}

IronMlStatus iron_ml_input_archive_read_tensor(IronMlInputArchive *a, const char *key,
                                               int64_t key_len, int32_t is_buffer, int32_t try_,
                                               IronMlTensor **out, char **message) {
    if (out) *out = nullptr;
    OwnedHandle made;
    IronMlStatus st = checked(message, [&] {
        require_archive(a);
        if (!out) throw ArgumentError{"no output slot"};
        std::string k = key_of(key, key_len);
        at::Tensor t;
        if (try_) {
            if (!a->archive.try_read(k, t, is_buffer != 0)) return;
        } else {
            a->archive.read(k, t, is_buffer != 0);
        }
        made.reset(new_handle(std::move(t)));
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_input_archive_read_archive(IronMlInputArchive *a, const char *key,
                                                int64_t key_len, IronMlInputArchive **out,
                                                char **message) {
    if (out) *out = nullptr;
    std::unique_ptr<IronMlInputArchive> made;
    IronMlStatus st = checked(message, [&] {
        require_archive(a);
        if (!out) throw ArgumentError{"no output slot"};
        made = std::make_unique<IronMlInputArchive>();
        a->archive.read(key_of(key, key_len), made->archive);
    });
    if (st == IRON_ML_OK) *out = made.release();
    return st;
}

IronMlStatus iron_ml_input_archive_read_value(IronMlInputArchive *a, const char *key,
                                              int64_t key_len, int32_t kind, int64_t *i,
                                              double *f, char **s, int64_t *s_len, char **message) {
    if (s) *s = nullptr;
    if (s_len) *s_len = 0;
    int64_t iv = 0;
    double fv = 0.0;
    std::string sv;
    IronMlStatus st = checked(message, [&] {
        require_archive(a);
        if (!i || !f || !s || !s_len) throw ArgumentError{"no output slot"};
        std::string k = key_of(key, key_len);
        c10::IValue v;
        a->archive.read(k, v);
        switch (kind) {
            case IRON_ML_VALUE_INT:
                TORCH_CHECK_TYPE(v.isInt(), "the value of '" + k + "' is a " + v.tagKind() + ", not an int");
                iv = v.toInt();
                break;
            case IRON_ML_VALUE_FLOAT:
                TORCH_CHECK_TYPE(v.isDouble(), "the value of '" + k + "' is a " + v.tagKind() + ", not a float");
                fv = v.toDouble();
                break;
            case IRON_ML_VALUE_BOOL:
                TORCH_CHECK_TYPE(v.isBool(), "the value of '" + k + "' is a " + v.tagKind() + ", not a bool");
                iv = v.toBool() ? 1 : 0;
                break;
            case IRON_ML_VALUE_STRING:
                TORCH_CHECK_TYPE(v.isString(), "the value of '" + k + "' is a " + v.tagKind() + ", not a string");
                sv = v.toStringRef();
                break;
            default: throw ArgumentError{"unknown value kind " + std::to_string(kind)};
        }
    });
    if (st == IRON_ML_OK) {
        *i = iv;
        *f = fv;
        if (kind == IRON_ML_VALUE_STRING) {
            *s = copy_message(sv);
            *s_len = static_cast<int64_t>(sv.size());
        }
    }
    return st;
}

IronMlStatus iron_ml_save_tensors(IronMlTensor *const *items, int64_t n, const char *path,
                                  int64_t path_len, char **message) {
    return checked(message, [&] {
        std::vector<at::Tensor> ts = tensor_list(items, n);
        ArchiveFile file(path_of(path, path_len));
        torch::save(ts, file.writer());
        file.commit();
    });
}

IronMlStatus iron_ml_load_tensors(const char *path, int64_t path_len, IronMlTensor ***out,
                                  int64_t *count, char **message) {
    return produce_list(out, count, message, [&] {
        std::vector<at::Tensor> ts;
        std::string p = path_of(path, path_len);
        verify_archive_checksums(p);
        torch::load(ts, p);
        return ts;
    });
}

}  // extern "C"

// ── Autocast ────────────────────────────────────────────────────────────────

namespace {

c10::DeviceType autocast_device(int32_t type) {
    if (type == IRON_ML_DEVICE_CPU) return c10::DeviceType::CPU;
    if (type == IRON_ML_DEVICE_CUDA) return c10::DeviceType::CUDA;
    throw iron_ml::ArgumentError{"unknown device type " + std::to_string(type)};
}

}  // namespace

IronMlStatus iron_ml_autocast_guard_new(int32_t device_type, int32_t has_dtype, int32_t dtype,
                                        int32_t enabled, int32_t has_cache, int32_t cache_enabled,
                                        IronMlGuard **out, char **message) {
    using namespace iron_ml;
    if (out) *out = nullptr;
    return checked(message, [&] {
        if (!out) throw ArgumentError{"no output slot"};
        c10::DeviceType dev = autocast_device(device_type);
        // Upstream turns a CUDA region off with a warning when there is no
        // CUDA; here an enabled one is refused, as every CUDA request is.
        if (dev == c10::DeviceType::CUDA && enabled) (void)device_of(device_type, 0);
        // Without a dtype the region keeps the thread's (upstream
        // torch.get_autocast_dtype).
        c10::ScalarType st = has_dtype ? dtype_of(dtype) : at::autocast::get_autocast_dtype(dev);
        if (st != at::kHalf && st != at::kBFloat16)
            throw ArgumentError{std::string("autocast lowers precision to Float16 or BFloat16, not ") +
                                c10::toString(st)};
        bool cache = has_cache ? cache_enabled != 0 : at::autocast::is_autocast_cache_enabled();
        auto g = std::make_unique<IronMlGuard>();
        g->thread = std::this_thread::get_id();
        g->kind = -1;
        g->autocast = std::make_unique<IronMlAutocast>(
            IronMlAutocast{dev, at::autocast::is_autocast_enabled(dev), at::autocast::get_autocast_dtype(dev),
                           at::autocast::is_autocast_cache_enabled()});
        // Upstream autocast.__enter__, in its order.
        at::autocast::set_autocast_enabled(dev, enabled != 0);
        at::autocast::set_autocast_dtype(dev, st);
        at::autocast::increment_nesting();
        at::autocast::set_autocast_cache_enabled(cache);
        *out = g.release();
    });
}

int32_t iron_ml_autocast_enabled(int32_t device_type) {
    try {
        return at::autocast::is_autocast_enabled(autocast_device(device_type)) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

int32_t iron_ml_autocast_dtype(int32_t device_type) {
    try {
        return iron_ml::dtype_code(at::autocast::get_autocast_dtype(autocast_device(device_type)));
    } catch (...) {
        return IRON_ML_DTYPE_OTHER;
    }
}

int32_t iron_ml_autocast_cache_enabled(void) {
    try {
        return at::autocast::is_autocast_cache_enabled() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// ── Reproducibility and runtime switches ────────────────────────────────────

namespace {

bool cuda_build_available() {
    return std::string(IRON_ML_BACKEND_KIND) == "cuda" && torch::cuda::is_available();
}

// The process environment is read and written under one lock: setenv is
// not safe against a concurrent getenv in another thread of the bridge.
std::mutex env_lock;

std::string cublas_config() {
    std::lock_guard<std::mutex> lock(env_lock);
    const char *v = std::getenv("CUBLAS_WORKSPACE_CONFIG");
    return v ? std::string(v) : std::string();
}

// ":SIZE:COUNT" repeated, each a positive decimal number.
bool well_formed_cublas_config(const std::string &v) {
    if (v.empty()) return false;
    size_t i = 0;
    int fields = 0;
    while (i < v.size()) {
        if (v[i] != ':') return false;
        size_t j = ++i;
        while (j < v.size() && v[j] >= '0' && v[j] <= '9') j++;
        if (j == i || (j - i) > 9) return false;
        fields++;
        i = j;
    }
    return fields % 2 == 0;
}

}  // namespace

int32_t iron_ml_cuda_work_started(void) {
    try {
        if (!cuda_build_available()) return 0;
        auto n = static_cast<c10::DeviceIndex>(torch::cuda::device_count());
        for (c10::DeviceIndex i = 0; i < n; i++)
            if (at::detail::getCUDAHooks().hasPrimaryContext(i)) return 1;
        return 0;
    } catch (...) {
        return 0;
    }
}

int32_t iron_ml_cudnn_is_available(void) {
    try {
        return cuda_build_available() && at::globalContext().userEnabledCuDNN() &&
                       torch::cuda::cudnn_is_available()
                   ? 1
                   : 0;
    } catch (...) {
        return 0;
    }
}

int64_t iron_ml_cudnn_version(void) {
    try {
        return iron_ml_cudnn_is_available() ? static_cast<int64_t>(at::detail::getCUDAHooks().versionCuDNN())
                                            : 0;
    } catch (...) {
        return 0;
    }
}

IronMlStatus iron_ml_set_deterministic_algorithms(int32_t on, int32_t warn_only, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        at::globalContext().setDeterministicAlgorithms(on != 0, warn_only != 0);
    });
}

int32_t iron_ml_deterministic_algorithms(void) {
    return at::globalContext().deterministicAlgorithms() ? 1 : 0;
}

int32_t iron_ml_deterministic_algorithms_warn_only(void) {
    return at::globalContext().deterministicAlgorithmsWarnOnly() ? 1 : 0;
}

IronMlStatus iron_ml_flag_set(int32_t flag, int32_t on, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        auto &c = at::globalContext();
        switch (flag) {
            case IRON_ML_FLAG_CUDNN_DETERMINISTIC: c.setDeterministicCuDNN(on != 0); break;
            case IRON_ML_FLAG_CUDNN_BENCHMARK: c.setBenchmarkCuDNN(on != 0); break;
            case IRON_ML_FLAG_CUBLAS_TF32: c.setAllowTF32CuBLAS(on != 0); break;
            case IRON_ML_FLAG_CUDNN_TF32: c.setAllowTF32CuDNN(on != 0); break;
            default: throw ArgumentError{"unknown switch " + std::to_string(flag)};
        }
    });
}

int32_t iron_ml_flag(int32_t flag) {
    try {
        auto &c = at::globalContext();
        switch (flag) {
            case IRON_ML_FLAG_CUDNN_DETERMINISTIC: return c.deterministicCuDNN() ? 1 : 0;
            case IRON_ML_FLAG_CUDNN_BENCHMARK: return c.benchmarkCuDNN() ? 1 : 0;
            case IRON_ML_FLAG_CUBLAS_TF32: return c.allowTF32CuBLAS() ? 1 : 0;
            case IRON_ML_FLAG_CUDNN_TF32: return c.allowTF32CuDNN() ? 1 : 0;
            default: return -1;
        }
    } catch (...) {
        return -1;
    }
}

IronMlStatus iron_ml_set_float32_matmul_precision(int32_t precision, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        static const char *names[] = {"highest", "high", "medium"};
        if (precision < 0 || precision > 2)
            throw ArgumentError{"unknown matmul precision " + std::to_string(precision)};
        at::globalContext().setFloat32MatmulPrecision(names[precision]);
    });
}

int32_t iron_ml_float32_matmul_precision(void) {
    try {
        switch (at::globalContext().float32MatmulPrecision()) {
            case at::Float32MatmulPrecision::HIGHEST: return 0;
            case at::Float32MatmulPrecision::HIGH: return 1;
            case at::Float32MatmulPrecision::MEDIUM: return 2;
        }
    } catch (...) {
    }
    return -1;
}

IronMlStatus iron_ml_set_num_threads(int64_t n, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        if (n < 1 || n > 65536) throw ArgumentError{"a thread count of " + std::to_string(n)};
        at::set_num_threads(static_cast<int>(n));
    });
}

int64_t iron_ml_num_threads(void) { return static_cast<int64_t>(at::get_num_threads()); }

IronMlStatus iron_ml_set_num_interop_threads(int64_t n, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        if (n < 1 || n > 65536) throw ArgumentError{"a thread count of " + std::to_string(n)};
        at::set_num_interop_threads(static_cast<int>(n));
    });
}

int64_t iron_ml_num_interop_threads(void) { return static_cast<int64_t>(at::get_num_interop_threads()); }

IronMlStatus iron_ml_set_cublas_workspace_config(const char *config, int64_t len, char **message) {
    using namespace iron_ml;
    return checked(message, [&] {
        check_buffer(config, len);
        std::string v(config ? config : "", static_cast<size_t>(len));
        if (!well_formed_cublas_config(v))
            throw ArgumentError{"CUBLAS_WORKSPACE_CONFIG \"" + v +
                                "\" is not \":SIZE:COUNT\" (such as \":4096:8\")"};
        std::string now = cublas_config();
        if (now == v) return;
        if (iron_ml_cuda_work_started())
            throw ArgumentError{"CUDA work has already run in this process, so cuBLAS has read "
                                "CUBLAS_WORKSPACE_CONFIG (" +
                                (now.empty() ? std::string("unset") : "\"" + now + "\"") +
                                "): set it before the first CUDA operation"};
        std::lock_guard<std::mutex> lock(env_lock);
#if defined(_WIN32)
        if (_putenv_s("CUBLAS_WORKSPACE_CONFIG", v.c_str()) != 0)
#else
        if (setenv("CUBLAS_WORKSPACE_CONFIG", v.c_str(), 1) != 0)
#endif
            throw ArgumentError{"could not set CUBLAS_WORKSPACE_CONFIG"};
    });
}

char *iron_ml_cublas_workspace_config(void) {
    std::string v = cublas_config();
    if (v.empty()) return nullptr;
    return iron_ml::copy_message(v);
}
