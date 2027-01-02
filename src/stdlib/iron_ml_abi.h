#ifndef IRON_ML_ABI_H
#define IRON_ML_ABI_H

/* iron_ml_abi.h -- the C ABI of the ml backend bridge (src/ml/bridge).
 *
 * The bridge is C++ compiled against one LibTorch distribution; programs
 * that `import ml` reach it only through the functions below, from the
 * stdlib shim src/stdlib/iron_ml.c. The rules of the boundary:
 *
 *   - Handles are opaque. A tensor handle holds one counted reference to
 *     its own LibTorch tensor; iron_ml_tensor_retain adds a reference and
 *     iron_ml_tensor_release drops one, freeing the handle with the last.
 *     A view (transpose) is a new handle whose tensor shares the storage,
 *     so releasing the handle it came from leaves the view readable.
 *   - Arguments are fixed-width scalars and pointer/length buffers. Input
 *     buffers are borrowed for the duration of the call only.
 *   - A fallible function returns an IronMlStatus. On failure it stores a
 *     message the caller owns (free it with iron_ml_string_free) in
 *     *message, leaves every output slot empty (NULL or untouched for
 *     scalars) and has released whatever it built on the way. No C++
 *     exception crosses the boundary.
 *   - A function that cannot fail returns its result directly.
 *
 *   - An optional argument is a has-flag followed by its value; a Scalar
 *     is (kind, integer, double) with kind -1 for an absent one.
 *
 * The operator entry points (iron_ml_op_*) are generated from LibTorch's
 * schemas by src/ml/gen/ml_ops.py into iron_ml_ops_abi.h, included below,
 * and are part of this ABI. Their table has its own digest
 * (IRON_ML_OPS_DIGEST, returned by iron_ml_ops_digest) that the shim
 * compares with the loaded bridge's, so a package built from another
 * generation of the table is refused even at the same version.
 *
 * IRON_ML_ABI_VERSION changes whenever a declaration below changes in a
 * way an existing caller or bridge would misread: the compiler refuses a
 * backend package built for another version, and the shim checks the
 * loaded bridge again before every call that reports a status. It also changes
 * when a bridge must not be replaced by an older one of the same
 * declarations: 11 writes archive files itself and checks their
 * checksums (#1780), and a program built for it must not get a bridge
 * that ends the process on a full disk; 12 compares an archive with the
 * module or the optimizer that loads it and copies into the module's own
 * tensors (#2450, #2497), and a program built for it must not get a
 * bridge that loads a file of other sizes. 15 adds iron_ml_layer_call
 * and the layer kinds from IRON_ML_LAYER_MULTIHEAD_ATTENTION on (#2813);
 * 13 and 14 were used by packages built from branches. 17 adds the
 * CUDA memory counters (#2498); 16 was used by packages built from its
 * branch. 19 adds the gradient scaler and the options of an autocast
 * region (#2814); 18 is taken by the branch of #2811. 22 refuses a CTC
 * target label outside the classes of log_probs (#2844), and a program
 * built for it must not get a bridge that reads outside the tensor for
 * one; 20 and 21 are taken by the branches of #2811 and #2815. 23 lists
 * a tensor registered under two names once in
 * iron_ml_module_named_tensors (every_name lists each name) and refuses
 * a list of parameters that holds one tensor twice (#2839): a program
 * built for it must not get a bridge that steps a tied weight twice.
 * 24 adds iron_ml_cudnn_version, and its cudnn_* entries fail where
 * cuDNN is missing instead of ending the process (#2810, #2811); a
 * program built for it must not get a bridge that aborts there. 25 makes
 * the state of the parameters of a group added to an Adagrad and refuses
 * to save an empty state (#2838): a program built for it must not get a
 * bridge that ends the process in that save. 26 gives
 * iron_ml_manual_seed a status, takes a failure a callback reported
 * whatever the callback returned, and refuses an undefined loss before
 * the step (#1926). 27 saves an LBFGS that has stepped (#2829): a
 * program built for it must not get a bridge that refuses that save.
 * 28 refuses a second group of an LBFGS (#3245): a program built for it
 * must not get a bridge that takes the group and then fails every step.
 * 29 adds TorchScript modules and their values (#2815). 30 adds files
 * torch.save wrote (#2815). 31 adds hooks on autograd nodes, hooks after a
 * gradient is accumulated and callbacks queued for the end of a backward
 * (#2815). 32 changes no declaration: with cuDNN missing, a TorchScript
 * graph that reaches it runs without it or fails, where a bridge before it
 * ends the process (#2927). 33 changes no declaration: cuDNN's joined
 * convolution and ReLU get only operands LibTorch's kept plans describe,
 * where a bridge before it can give wrong numbers (#4174).
 * 34 converts only the floating point and complex tensors of a module, and
 * their gradients, in iron_ml_module_to, and refuses another element type
 * (#4159): a program built for it must not get a bridge that turns a count
 * or an index into a floating point number. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IRON_ML_ABI_VERSION 34

#if defined(_WIN32)
#  if defined(IRON_ML_BRIDGE_BUILD)
#    define IRON_ML_API __declspec(dllexport)
#  else
#    define IRON_ML_API __declspec(dllimport)
#  endif
#elif defined(IRON_ML_BRIDGE_BUILD)
#  define IRON_ML_API __attribute__((visibility("default")))
#else
#  define IRON_ML_API
#endif

typedef struct IronMlTensor IronMlTensor;
typedef struct IronMlGenerator IronMlGenerator;

/* Status codes. They map one to one onto MlErrorKind in stdlib/ml.iron;
 * the LibTorch exception classes come first. */
typedef int32_t IronMlStatus;
enum {
    IRON_ML_OK                  = 0,
    IRON_ML_ERR_TORCH           = 1,  /* c10::Error of no narrower class */
    IRON_ML_ERR_INDEX           = 2,  /* c10::IndexError */
    IRON_ML_ERR_VALUE           = 3,  /* c10::ValueError */
    IRON_ML_ERR_TYPE            = 4,  /* c10::TypeError */
    IRON_ML_ERR_NOT_IMPLEMENTED = 5,  /* c10::NotImplementedError */
    IRON_ML_ERR_OUT_OF_MEMORY   = 6,  /* c10::OutOfMemoryError, std::bad_alloc */
    IRON_ML_ERR_ARGUMENT        = 7,  /* rejected by the bridge before LibTorch */
    IRON_ML_ERR_BACKEND         = 8,  /* any other exception; ABI mismatch */
    IRON_ML_ERR_DEVICE          = 9   /* the device is not available: a CPU
                                       * backend, no driver, no such index */
};

/* Device types: the CPU, and CUDA in a CUDA backend package. */
enum {
    IRON_ML_DEVICE_CPU  = 0,
    IRON_ML_DEVICE_CUDA = 1
};

/* Element types the ABI names. A tensor of any other type reports
 * IRON_ML_DTYPE_OTHER. */
enum {
    IRON_ML_DTYPE_OTHER      = -1,
    IRON_ML_DTYPE_FLOAT32    = 0,
    IRON_ML_DTYPE_FLOAT64    = 1,
    IRON_ML_DTYPE_FLOAT16    = 2,
    IRON_ML_DTYPE_BFLOAT16   = 3,
    IRON_ML_DTYPE_INT8       = 4,
    IRON_ML_DTYPE_INT16      = 5,
    IRON_ML_DTYPE_INT32      = 6,
    IRON_ML_DTYPE_INT64      = 7,
    IRON_ML_DTYPE_UINT8      = 8,
    IRON_ML_DTYPE_BOOL       = 9,
    IRON_ML_DTYPE_COMPLEX64  = 10,
    IRON_ML_DTYPE_COMPLEX128 = 11
};

/* Tensor layouts (upstream c10::Layout). */
enum {
    IRON_ML_LAYOUT_STRIDED    = 0,
    IRON_ML_LAYOUT_SPARSE     = 1,
    IRON_ML_LAYOUT_SPARSE_CSR = 2,
    IRON_ML_LAYOUT_SPARSE_CSC = 3,
    IRON_ML_LAYOUT_SPARSE_BSR = 4,
    IRON_ML_LAYOUT_SPARSE_BSC = 5,
    IRON_ML_LAYOUT_MKLDNN     = 6,
    IRON_ML_LAYOUT_JAGGED     = 7
};

/* Memory formats (upstream c10::MemoryFormat). */
enum {
    IRON_ML_MEMORY_FORMAT_CONTIGUOUS       = 0,
    IRON_ML_MEMORY_FORMAT_PRESERVE         = 1,
    IRON_ML_MEMORY_FORMAT_CHANNELS_LAST    = 2,
    IRON_ML_MEMORY_FORMAT_CHANNELS_LAST_3D = 3
};

/* A c10::Scalar: an integer (i), a float (f) or a Bool (i is 0 or 1). An
 * optional Scalar argument is absent when its kind is negative. */
enum {
    IRON_ML_SCALAR_INT   = 0,
    IRON_ML_SCALAR_FLOAT = 1,
    IRON_ML_SCALAR_BOOL  = 2
};
typedef struct {
    int32_t kind;
    int64_t i;
    double  f;
} IronMlScalar;

/* ── Bridge identity ─────────────────────────────────────────────────── */

IRON_ML_API int32_t     iron_ml_abi_version(void);
/* The LibTorch version the bridge was built against ("2.15.0+cpu").
 * Static storage. */
IRON_ML_API const char *iron_ml_backend_version(void);
/* Tensor handles alive now (made and not yet released). */
IRON_ML_API int64_t     iron_ml_live_tensors(void);
IRON_ML_API void        iron_ml_string_free(char *message);
/* "cpu" or "cuda": the LibTorch flavor the bridge was built against.
 * Static storage. */
IRON_ML_API const char *iron_ml_backend_kind(void);
/* IRON_ML_OPS_DIGEST of the generated entries the bridge was built with
 * (iron_ml_ops_abi.h). Static storage. */
IRON_ML_API const char *iron_ml_ops_digest(void);

/* ── Devices ─────────────────────────────────────────────────────────── */

/* 1 when LibTorch can use a CUDA device (a CUDA backend with a driver and
 * at least one device); always 0 in a CPU backend. */
IRON_ML_API int32_t      iron_ml_cuda_is_available(void);
IRON_ML_API int64_t      iron_ml_cuda_device_count(void);
/* The driver's name of CUDA device `index` ("NVIDIA GeForce RTX 4080"),
 * owned by the caller (iron_ml_string_free). */
IRON_ML_API IronMlStatus iron_ml_cuda_device_name(int64_t index, char **name, char **message);
/* The bytes LibTorch's caching allocator counts on a CUDA device (upstream
 * torch.cuda.memory_allocated, memory_reserved, max_memory_allocated,
 * max_memory_reserved): what tensors hold now, what the allocator holds
 * from the driver now (tensors plus cached blocks), and the peaks of both
 * since the process started or the last reset. All 0 before the first
 * CUDA allocation of the process. IRON_ML_ERR_DEVICE without CUDA or for
 * an index past the last device, IRON_ML_ERR_ARGUMENT for the CPU device. */
enum {
    IRON_ML_CUDA_MEMORY_ALLOCATED     = 0,
    IRON_ML_CUDA_MEMORY_RESERVED      = 1,
    IRON_ML_CUDA_MEMORY_MAX_ALLOCATED = 2,
    IRON_ML_CUDA_MEMORY_MAX_RESERVED  = 3
};
IRON_ML_API IronMlStatus iron_ml_cuda_memory_stat(int32_t device_type, int64_t device_index,
                                                  int32_t stat, int64_t *bytes, char **message);
/* Upstream torch.cuda.reset_peak_memory_stats: both peaks of the device
 * become the current values. */
IRON_ML_API IronMlStatus iron_ml_cuda_reset_peak_memory_stats(int32_t device_type,
                                                              int64_t device_index,
                                                              char **message);
/* Upstream torch.cuda.empty_cache: the cached blocks no tensor holds go
 * back to the driver, on every device. IRON_ML_ERR_DEVICE without CUDA. */
IRON_ML_API IronMlStatus iron_ml_cuda_empty_cache(char **message);
/* Wait for the work queued on a device (a no-op on the CPU). */
IRON_ML_API IronMlStatus iron_ml_synchronize(int32_t device_type, int64_t device_index,
                                             char **message);
/* Seed every generator LibTorch uses (upstream torch::manual_seed). */
IRON_ML_API IronMlStatus iron_ml_manual_seed(uint64_t seed, char **message);

/* ── Handles ─────────────────────────────────────────────────────────── */

IRON_ML_API void iron_ml_tensor_retain(IronMlTensor *t);
IRON_ML_API void iron_ml_tensor_release(IronMlTensor *t);
/* Free the array of a tensor-list result (its handles are the caller's). */
IRON_ML_API void iron_ml_handles_free(IronMlTensor **items);

/* ── Generators ──────────────────────────────────────────────────────── */

/* A new random number generator for a device, seeded with `seed`: an
 * independent copy of the device's default generator (upstream
 * Generator::clone and set_current_seed). */
IRON_ML_API IronMlStatus iron_ml_generator_new(int32_t device_type, int64_t device_index,
                                               uint64_t seed, IronMlGenerator **out,
                                               char **message);
IRON_ML_API void         iron_ml_generator_release(IronMlGenerator *g);
IRON_ML_API uint64_t     iron_ml_generator_seed(const IronMlGenerator *g);

/* ── Construction ────────────────────────────────────────────────────── */

/* A tensor of the given element type and sizes holding a copy of `count`
 * host values on the given device. The host values are `values` read as
 * the C type of `host_type`: double (FLOAT64), float (FLOAT32), int64_t
 * (INT64) or bool (BOOL); count must equal the product of the sizes. The
 * tensor's element type is `host_type` too. */
IRON_ML_API IronMlStatus iron_ml_tensor_from_data(const void *values, int64_t count,
                                                  int32_t host_type,
                                                  const int64_t *sizes, int64_t ndim,
                                                  int32_t device_type, int64_t device_index,
                                                  IronMlTensor **out, char **message);

/* ── Inspection (cannot fail) ────────────────────────────────────────── */

/* 0 for an undefined tensor (an operator may return one, for example a
 * gradient it was asked not to compute); every other inspection reports
 * an undefined tensor as zero-dimensional and empty. */
IRON_ML_API int32_t iron_ml_tensor_defined(const IronMlTensor *t);
IRON_ML_API int64_t iron_ml_tensor_dim(const IronMlTensor *t);
IRON_ML_API int64_t iron_ml_tensor_numel(const IronMlTensor *t);
/* Write min(dim, cap) sizes (strides) to out; return dim. */
IRON_ML_API int64_t iron_ml_tensor_sizes(const IronMlTensor *t, int64_t *out, int64_t cap);
IRON_ML_API int64_t iron_ml_tensor_strides(const IronMlTensor *t, int64_t *out, int64_t cap);
IRON_ML_API int64_t iron_ml_tensor_storage_offset(const IronMlTensor *t);
IRON_ML_API int32_t iron_ml_tensor_is_contiguous(const IronMlTensor *t);
/* 1 when both tensors read the same storage (upstream Tensor::is_alias_of). */
IRON_ML_API int32_t iron_ml_tensor_is_alias_of(const IronMlTensor *a, const IronMlTensor *b);
IRON_ML_API int32_t iron_ml_tensor_requires_grad(const IronMlTensor *t);
IRON_ML_API int32_t iron_ml_tensor_device_type(const IronMlTensor *t);
IRON_ML_API int64_t iron_ml_tensor_device_index(const IronMlTensor *t);
/* IRON_ML_DTYPE_* of the elements. */
IRON_ML_API int32_t iron_ml_tensor_dtype(const IronMlTensor *t);
/* Upstream's name of the element type ("Double", "Float"). Static storage. */
IRON_ML_API const char *iron_ml_tensor_dtype_name(const IronMlTensor *t);

/* ── Reading values ──────────────────────────────────────────────────── */

/* Every element in row-major order of the logical sizes, converted to the
 * C type of `host_type` (as for iron_ml_tensor_from_data), into
 * out[0 .. count); count must equal numel. */
IRON_ML_API IronMlStatus iron_ml_tensor_copy_data(const IronMlTensor *t, int32_t host_type,
                                                  void *out, int64_t count, char **message);

/* Zero-copy read access: a new handle in *view on a CPU tensor with the
 * element type `host_type` and contiguous row-major storage, and the
 * address of its first element in *data. The view is `t` itself (sharing
 * its storage, *copied = 0) when t is already such a tensor, and a
 * contiguous copy otherwise (*copied = 1); a CUDA tensor or another
 * element type is an ARGUMENT error. *data stays valid while the view
 * handle is retained, whatever happens to t's handle. */
IRON_ML_API IronMlStatus iron_ml_tensor_host_view(const IronMlTensor *t, int32_t host_type,
                                                  IronMlTensor **view, int64_t *data,
                                                  int32_t *copied, char **message);

/* ── Autograd ────────────────────────────────────────────────────────── */

IRON_ML_API IronMlStatus iron_ml_tensor_backward(const IronMlTensor *t, char **message);
/* The accumulated gradient: a new handle, or *out = NULL with IRON_ML_OK
 * when the gradient is undefined. */
IRON_ML_API IronMlStatus iron_ml_tensor_grad(const IronMlTensor *t, IronMlTensor **out,
                                             char **message);

/* ── Operations ──────────────────────────────────────────────────────── */

/* The tensor on another device (upstream Tensor::to(Device)); the same
 * tensor when it is already there. */
IRON_ML_API IronMlStatus iron_ml_to_device(const IronMlTensor *a, int32_t device_type,
                                           int64_t device_index, IronMlTensor **out,
                                           char **message);

/* ── Autograd frontend (stdlib/ml_autograd.iron) ─────────────────────── */

/* Upstream Tensor::backward(gradient, retain_graph, create_graph, inputs):
 * gradient may be NULL (a one-element tensor's implicit 1);
 * retain_graph < 0 is upstream's default (create_graph); the n inputs, when
 * n > 0, are the only leaves gradients accumulate into. */
IRON_ML_API IronMlStatus iron_ml_tensor_backward_with(const IronMlTensor *t,
                                                      const IronMlTensor *gradient,
                                                      int32_t retain_graph, int32_t create_graph,
                                                      IronMlTensor *const *inputs, int64_t n,
                                                      char **message);
/* Replace the accumulated gradient (upstream mutable_grad() = g); g NULL
 * makes it undefined. */
IRON_ML_API IronMlStatus iron_ml_tensor_set_grad(const IronMlTensor *t, const IronMlTensor *g,
                                                 char **message);
/* The name of the node that made t ("MulBackward0"), owned by the caller,
 * or NULL for a leaf or a tensor outside the graph. */
IRON_ML_API char        *iron_ml_tensor_grad_fn_name(const IronMlTensor *t);
/* Upstream torch::autograd::grad: the gradients of the outputs with respect
 * to the n_in inputs, one handle per input (NULL for an unused input when
 * allow_unused). grad_outputs holds n_go entries (0: implicit ones; a NULL
 * entry: none for that output). retain_graph < 0 is upstream's default.
 * The array is the caller's (iron_ml_handles_free) and so are the handles. */
IRON_ML_API IronMlStatus iron_ml_autograd_grad(IronMlTensor *const *outputs, int64_t n_out,
                                               IronMlTensor *const *inputs, int64_t n_in,
                                               IronMlTensor *const *grad_outputs, int64_t n_go,
                                               int32_t retain_graph, int32_t create_graph,
                                               int32_t allow_unused, IronMlTensor ***out,
                                               char **message);

/* Thread-local autograd modes. */
IRON_ML_API int32_t iron_ml_grad_mode_enabled(void);
IRON_ML_API void    iron_ml_grad_mode_set(int32_t on);
IRON_ML_API int32_t iron_ml_inference_mode_enabled(void);
IRON_ML_API int32_t iron_ml_anomaly_mode_enabled(void);
IRON_ML_API void    iron_ml_anomaly_mode_set(int32_t on, int32_t check_nan);

/* Scoped mode guards (upstream AutoGradMode, NoGradGuard, InferenceMode,
 * DetectAnomalyGuard): a guard sets the mode on the calling thread and its
 * release restores the previous one. A guard is released on the thread
 * that made it; released on another thread it restores nothing there
 * (the modes are per thread) and is only freed. */
enum {
    IRON_ML_GUARD_GRAD      = 0,   /* AutoGradMode(on) */
    IRON_ML_GUARD_INFERENCE = 1,   /* c10::InferenceMode(on) */
    IRON_ML_GUARD_ANOMALY   = 2    /* DetectAnomalyGuard(check_nan = on) */
};
typedef struct IronMlGuard IronMlGuard;
IRON_ML_API IronMlGuard *iron_ml_guard_new(int32_t kind, int32_t on);
IRON_ML_API void         iron_ml_guard_release(IronMlGuard *g);

/* Autocast (upstream torch.autocast(device_type, dtype, enabled,
 * cache_enabled)): a region of automatic mixed precision for one device
 * type on the calling thread, or with enabled 0 a region where it is off.
 * dtype (IRON_ML_DTYPE_FLOAT16 or _BFLOAT16) is the lower precision; with
 * has_dtype 0 the region keeps the thread's autocast dtype for the device
 * type (Float16 on CUDA and BFloat16 on the CPU unless an outer region set
 * another). With has_cache 0 the weight cast cache keeps its setting.
 * Released with iron_ml_guard_release, which restores the thread's
 * previous state and clears the cast cache when the outermost autocast
 * region ends. A CUDA region that is enabled needs CUDA
 * (IRON_ML_ERR_DEVICE); a dtype other than the two is IRON_ML_ERR_ARGUMENT. */
IRON_ML_API IronMlStatus iron_ml_autocast_guard_new(int32_t device_type, int32_t has_dtype,
                                                    int32_t dtype, int32_t enabled,
                                                    int32_t has_cache, int32_t cache_enabled,
                                                    IronMlGuard **out, char **message);
IRON_ML_API int32_t      iron_ml_autocast_enabled(int32_t device_type);
/* The thread's autocast dtype for a device type (upstream
 * torch.get_autocast_dtype), an IRON_ML_DTYPE_*; IRON_ML_DTYPE_OTHER for
 * an unknown device type. */
IRON_ML_API int32_t      iron_ml_autocast_dtype(int32_t device_type);
/* Whether autocast keeps casts of leaf tensors for the region (upstream
 * torch.is_autocast_cache_enabled), on the calling thread. */
IRON_ML_API int32_t      iron_ml_autocast_cache_enabled(void);

/* ── Reproducibility and runtime switches (stdlib/ml.iron) ───────────── */

/* Whether CUDA work has run in this process: a CUDA context exists on
 * some device. Settings LibTorch reads once at CUDA's first use
 * (CUBLAS_WORKSPACE_CONFIG) no longer take effect after that. */
IRON_ML_API int32_t      iron_ml_cuda_work_started(void);
/* Upstream torch::cuda::cudnn_is_available, and false when the bridge
 * turned cuDNN off because its engine libraries are missing. */
IRON_ML_API int32_t      iron_ml_cudnn_is_available(void);
/* Upstream at::detail::getCUDAHooks().versionCuDNN() (92600 for cuDNN
 * 9.26.0), and 0 where iron_ml_cudnn_is_available is false. */
IRON_ML_API int64_t      iron_ml_cudnn_version(void);
/* Upstream at::globalContext().setDeterministicAlgorithms. */
IRON_ML_API IronMlStatus iron_ml_set_deterministic_algorithms(int32_t on, int32_t warn_only,
                                                              char **message);
IRON_ML_API int32_t      iron_ml_deterministic_algorithms(void);
IRON_ML_API int32_t      iron_ml_deterministic_algorithms_warn_only(void);
/* Boolean switches of at::globalContext(). */
enum {
    IRON_ML_FLAG_CUDNN_DETERMINISTIC = 0,   /* setDeterministicCuDNN */
    IRON_ML_FLAG_CUDNN_BENCHMARK     = 1,   /* setBenchmarkCuDNN */
    IRON_ML_FLAG_CUBLAS_TF32         = 2,   /* setAllowTF32CuBLAS */
    IRON_ML_FLAG_CUDNN_TF32          = 3    /* setAllowTF32CuDNN */
};
IRON_ML_API IronMlStatus iron_ml_flag_set(int32_t flag, int32_t on, char **message);
IRON_ML_API int32_t      iron_ml_flag(int32_t flag);
/* Upstream setFloat32MatmulPrecision: 0 "highest", 1 "high", 2 "medium". */
IRON_ML_API IronMlStatus iron_ml_set_float32_matmul_precision(int32_t precision, char **message);
IRON_ML_API int32_t      iron_ml_float32_matmul_precision(void);
/* Upstream at::set_num_threads / get_num_threads (intra-op) and
 * set_num_interop_threads / get_num_interop_threads; the inter-op count
 * can be set once, before any inter-op work. */
IRON_ML_API IronMlStatus iron_ml_set_num_threads(int64_t n, char **message);
IRON_ML_API int64_t      iron_ml_num_threads(void);
IRON_ML_API IronMlStatus iron_ml_set_num_interop_threads(int64_t n, char **message);
IRON_ML_API int64_t      iron_ml_num_interop_threads(void);
/* Sets CUBLAS_WORKSPACE_CONFIG (":SIZE:COUNT" repeated) in this process.
 * Fails after CUDA work has run unless the variable already has this
 * value: cuBLAS has read it by then. */
IRON_ML_API IronMlStatus iron_ml_set_cublas_workspace_config(const char *config, int64_t len,
                                                             char **message);
/* The variable's value (the caller's, iron_ml_string_free), or NULL. */
IRON_ML_API char        *iron_ml_cublas_workspace_config(void);

/* ── Hooks and custom functions (stdlib/ml_autograd.iron) ────────────── */

/* A callback into Iron. The bridge calls fn(ctx, arg) and, for a callback
 * it keeps, release(ctx) exactly once when it no longer needs it: when the
 * hook is removed or the autograd node holding it is freed, which may be
 * on any thread. fn returns -1 after reporting its error with
 * iron_ml_callback_fail on the same thread; the bridge then throws, and
 * the operation that ran the callback (backward, Ml.grad, apply) returns
 * that status and message.
 *
 * A hook's arg is the gradient (a handle the callback borrows); it returns
 * 0 to keep the gradient or a handle the bridge takes over to replace it.
 * A custom function's forward and backward get an IronMlFunctionCall
 * (as an integer) and return 0 on success.
 *
 * Hooks and backward run where LibTorch's autograd engine runs them: on
 * the thread that called backward for CPU work, on the engine's device
 * thread for GPU work. Forward runs on the thread that called apply. */
typedef int64_t (*IronMlCallbackFn)(void *ctx, int64_t arg);
typedef void (*IronMlReleaseFn)(void *ctx);

/* Records the error a callback returns -1 for, on the calling thread. */
IRON_ML_API void iron_ml_callback_fail(int32_t code, const char *text, int64_t len);

/* Upstream Tensor::register_hook and remove_hook. The bridge owns ctx
 * from the call on, also when registering fails (it is released then). */
IRON_ML_API IronMlStatus iron_ml_tensor_register_hook(IronMlTensor *t, IronMlCallbackFn fn, void *ctx,
                                                      IronMlReleaseFn release, int64_t *id,
                                                      char **message);
IRON_ML_API IronMlStatus iron_ml_tensor_remove_hook(IronMlTensor *t, int64_t id, char **message);

/* An autograd node (upstream torch::autograd::Node), a counted reference to
 * it: iron_ml_node_release drops it. */
typedef struct IronMlNode IronMlNode;
/* The node that made t (upstream grad_fn), or *out NULL for a leaf or a
 * tensor made without gradient tracking. */
IRON_ML_API IronMlStatus iron_ml_tensor_grad_fn(const IronMlTensor *t, IronMlNode **out, char **message);
IRON_ML_API void         iron_ml_node_release(IronMlNode *n);
IRON_ML_API char        *iron_ml_node_name(const IronMlNode *n);
/* The nodes its gradients go to, one per input (upstream next_edges), NULL
 * for an input that needs none. The handles and the array (free it with
 * iron_ml_nodes_free) are the caller's. */
IRON_ML_API IronMlStatus iron_ml_node_next_functions(const IronMlNode *n, IronMlNode ***out,
                                                     int64_t *count, char **message);
IRON_ML_API void         iron_ml_nodes_free(IronMlNode **items);
/* A hook that runs before the node (post 0) or after it (post 1) in a
 * backward. fn's arg is an IronMlFunctionCall: iron_ml_call_inputs are the
 * gradients the node gets, iron_ml_call_outputs (post) the ones it
 * computed, and iron_ml_call_set_results replaces the inputs (post 0) or
 * the outputs (post 1); without it they stay. fn returns 0. The bridge
 * owns ctx from the call on, as for a tensor's hook. An id counts from 0
 * for each node and post; removing one that is gone does nothing. */
IRON_ML_API IronMlStatus iron_ml_node_register_hook(IronMlNode *n, int32_t post, IronMlCallbackFn fn,
                                                    void *ctx, IronMlReleaseFn release, int64_t *id,
                                                    char **message);
IRON_ML_API IronMlStatus iron_ml_node_remove_hook(IronMlNode *n, int32_t post, int64_t id, char **message);
/* A hook that runs after a backward has accumulated into the leaf's grad
 * (upstream Tensor.register_post_accumulate_grad_hook). fn's arg is the
 * leaf, a handle it borrows; it returns 0. */
IRON_ML_API IronMlStatus iron_ml_tensor_register_post_accumulate_grad_hook(
    IronMlTensor *t, IronMlCallbackFn fn, void *ctx, IronMlReleaseFn release, int64_t *id, char **message);
IRON_ML_API IronMlStatus iron_ml_tensor_remove_post_accumulate_grad_hook(IronMlTensor *t, int64_t id,
                                                                         char **message);
/* Upstream Engine::queue_callback: fn(ctx, 0) runs once the backward that
 * is running on this thread has computed every gradient. An error outside
 * a backward. */
IRON_ML_API IronMlStatus iron_ml_queue_callback(IronMlCallbackFn fn, void *ctx, IronMlReleaseFn release,
                                                char **message);

/* One call of a custom function's forward or backward, upstream's
 * AutogradContext with the call's inputs and results. It is valid only
 * while that callback runs, on its thread; any other use is
 * IRON_ML_ERR_ARGUMENT. */
typedef struct IronMlFunctionCall IronMlFunctionCall;

/* Upstream Function<T>::apply: forward(fwd_ctx, call) runs now, on this
 * thread, with gradients off; backward(bwd_ctx, call) when a gradient
 * flows back. The bridge owns bwd_ctx from the call on (bwd_release). */
IRON_ML_API IronMlStatus iron_ml_function_apply(IronMlCallbackFn forward, void *fwd_ctx,
                                                IronMlCallbackFn backward, void *bwd_ctx,
                                                IronMlReleaseFn bwd_release,
                                                IronMlTensor *const *inputs, int64_t n,
                                                IronMlTensor ***out, int64_t *count, char **message);
/* The call's inputs: forward's inputs, or backward's gradients (NULL for
 * an undefined gradient). Handles and array are the caller's. */
IRON_ML_API IronMlStatus iron_ml_call_inputs(IronMlFunctionCall *c, IronMlTensor ***out,
                                             int64_t *count, char **message);
/* The gradients a node computed, for a hook that runs after it. */
IRON_ML_API IronMlStatus iron_ml_call_outputs(IronMlFunctionCall *c, IronMlTensor ***out,
                                              int64_t *count, char **message);
/* The call's results: forward's outputs, or one gradient per input
 * (NULL for none). The handles stay the caller's. */
IRON_ML_API IronMlStatus iron_ml_call_set_results(IronMlFunctionCall *c, IronMlTensor *const *items,
                                                  int64_t n, char **message);
IRON_ML_API IronMlStatus iron_ml_call_save_for_backward(IronMlFunctionCall *c,
                                                        IronMlTensor *const *items, int64_t n,
                                                        char **message);
IRON_ML_API IronMlStatus iron_ml_call_saved(IronMlFunctionCall *c, IronMlTensor ***out,
                                            int64_t *count, char **message);
IRON_ML_API IronMlStatus iron_ml_call_mark_dirty(IronMlFunctionCall *c, IronMlTensor *const *items,
                                                 int64_t n, char **message);
IRON_ML_API IronMlStatus iron_ml_call_mark_non_differentiable(IronMlFunctionCall *c,
                                                              IronMlTensor *const *items, int64_t n,
                                                              char **message);
IRON_ML_API IronMlStatus iron_ml_call_set_materialize_grads(IronMlFunctionCall *c, int32_t on,
                                                            char **message);
IRON_ML_API IronMlStatus iron_ml_call_needs_input_grad(IronMlFunctionCall *c, int64_t i, int32_t *out,
                                                       char **message);
/* ctx->saved_data: a value of kind IRON_ML_DATA_* under a key. */
enum {
    IRON_ML_DATA_NONE   = 0,
    IRON_ML_DATA_INT    = 1,
    IRON_ML_DATA_FLOAT  = 2,
    IRON_ML_DATA_BOOL   = 3,
    IRON_ML_DATA_STRING = 4
};
IRON_ML_API IronMlStatus iron_ml_call_set_data(IronMlFunctionCall *c, const char *key, int64_t key_len,
                                               int32_t kind, int64_t i, double f, const char *s,
                                               int64_t s_len, char **message);
/* *kind is IRON_ML_DATA_NONE when the key is missing or holds another
 * kind than asked; *s is the caller's (free). */
IRON_ML_API IronMlStatus iron_ml_call_data(IronMlFunctionCall *c, const char *key, int64_t key_len,
                                           int32_t want, int32_t *kind, int64_t *i, double *f, char **s,
                                           int64_t *s_len, char **message);

/* ── Serialization (stdlib/ml_serialize.iron) ─────────────────────────── */

/* Upstream torch::serialize::OutputArchive and InputArchive, counted like
 * tensor handles. Values are written and read as IValues of these kinds. */
typedef struct IronMlOutputArchive IronMlOutputArchive;
typedef struct IronMlInputArchive IronMlInputArchive;
enum {
    IRON_ML_VALUE_INT    = 0,
    IRON_ML_VALUE_FLOAT  = 1,
    IRON_ML_VALUE_BOOL   = 2,
    IRON_ML_VALUE_STRING = 3
};
IRON_ML_API IronMlStatus iron_ml_output_archive_new(IronMlOutputArchive **out, char **message);
IRON_ML_API void         iron_ml_output_archive_release(IronMlOutputArchive *a);
IRON_ML_API IronMlStatus iron_ml_output_archive_write_tensor(IronMlOutputArchive *a,
                                                             const char *key, int64_t key_len,
                                                             const IronMlTensor *t,
                                                             int32_t is_buffer, char **message);
IRON_ML_API IronMlStatus iron_ml_output_archive_write_archive(IronMlOutputArchive *a,
                                                              const char *key, int64_t key_len,
                                                              IronMlOutputArchive *child,
                                                              char **message);
/* A number, Bool or string value: kind IRON_ML_VALUE_*, with i (Int,
 * Bool), f (Float) or s/s_len (String). */
IRON_ML_API IronMlStatus iron_ml_output_archive_write_value(IronMlOutputArchive *a,
                                                            const char *key, int64_t key_len,
                                                            int32_t kind, int64_t i, double f,
                                                            const char *s, int64_t s_len,
                                                            char **message);
IRON_ML_API IronMlStatus iron_ml_output_archive_save_to(IronMlOutputArchive *a, const char *path,
                                                        int64_t path_len, char **message);
/* device_type < 0: tensors go back where they were saved. */
IRON_ML_API IronMlStatus iron_ml_input_archive_load(const char *path, int64_t path_len,
                                                    int32_t device_type, int64_t device_index,
                                                    IronMlInputArchive **out, char **message);
IRON_ML_API void         iron_ml_input_archive_release(IronMlInputArchive *a);
/* The keys as one malloc'd string, each followed by '\n' (owned by the
 * caller, iron_ml_string_free). */
IRON_ML_API IronMlStatus iron_ml_input_archive_keys(IronMlInputArchive *a, char **keys,
                                                    char **message);
/* *out NULL with IRON_ML_OK when try_ is set and the key is absent. */
IRON_ML_API IronMlStatus iron_ml_input_archive_read_tensor(IronMlInputArchive *a, const char *key,
                                                           int64_t key_len, int32_t is_buffer,
                                                           int32_t try_, IronMlTensor **out,
                                                           char **message);
IRON_ML_API IronMlStatus iron_ml_input_archive_read_archive(IronMlInputArchive *a,
                                                            const char *key, int64_t key_len,
                                                            IronMlInputArchive **out,
                                                            char **message);
/* A value of the given kind; another kind is a TYPE error. *s (String) is
 * owned by the caller, with its *s_len bytes (it may hold zero bytes). */
IRON_ML_API IronMlStatus iron_ml_input_archive_read_value(IronMlInputArchive *a, const char *key,
                                                          int64_t key_len, int32_t kind,
                                                          int64_t *i, double *f, char **s,
                                                          int64_t *s_len, char **message);

/* Upstream torch::save / torch::load of a tensor list. */
IRON_ML_API IronMlStatus iron_ml_save_tensors(IronMlTensor *const *items, int64_t n,
                                              const char *path, int64_t path_len,
                                              char **message);
IRON_ML_API IronMlStatus iron_ml_load_tensors(const char *path, int64_t path_len,
                                              IronMlTensor ***out, int64_t *count,
                                              char **message);

/* The upstream operators, one entry per generated overload. */
/* ── Modules (stdlib/ml_nn.iron) ─────────────────────────────────────────────
 * A counted reference to a torch::nn::Module. iron_ml_module_new makes a
 * plain one (an Iron-defined model); the iron_ml_layer_* entries make the
 * built-in layers. Names lists are '\n'-joined, one per item. */
typedef struct IronMlModule IronMlModule;

IRON_ML_API IronMlStatus iron_ml_module_new(const char *name, int64_t name_len, IronMlModule **out,
                                            char **message);
IRON_ML_API void iron_ml_module_release(IronMlModule *m);
IRON_ML_API char *iron_ml_module_name(IronMlModule *m);
IRON_ML_API char *iron_ml_module_describe(IronMlModule *m);
IRON_ML_API IronMlStatus iron_ml_module_register_parameter(IronMlModule *m, const char *name, int64_t name_len,
                                                           const IronMlTensor *t, int32_t requires_grad,
                                                           IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_module_register_buffer(IronMlModule *m, const char *name, int64_t name_len,
                                                        const IronMlTensor *t, IronMlTensor **out,
                                                        char **message);
IRON_ML_API IronMlStatus iron_ml_module_register_module(IronMlModule *m, const char *name, int64_t name_len,
                                                        IronMlModule *child, char **message);
IRON_ML_API IronMlStatus iron_ml_module_named_tensors(IronMlModule *m, int32_t buffers, int32_t recurse,
                                                      int32_t every_name, char **names, IronMlTensor ***out,
                                                      int64_t *count, char **message);
IRON_ML_API IronMlStatus iron_ml_module_named_children(IronMlModule *m, int32_t recurse, char **names,
                                                       IronMlModule ***out, int64_t *count, char **message);
IRON_ML_API void iron_ml_modules_free(IronMlModule **items);
IRON_ML_API IronMlStatus iron_ml_module_train(IronMlModule *m, int32_t on, char **message);
IRON_ML_API int32_t iron_ml_module_is_training(IronMlModule *m);
IRON_ML_API IronMlStatus iron_ml_module_to(IronMlModule *m, int32_t has_device, int32_t device_type,
                                           int64_t device_index, int32_t has_dtype, int32_t dtype,
                                           char **message);
IRON_ML_API IronMlStatus iron_ml_module_zero_grad(IronMlModule *m, int32_t set_to_none, char **message);
IRON_ML_API IronMlStatus iron_ml_module_save(IronMlModule *m, IronMlOutputArchive *a, char **message);
IRON_ML_API IronMlStatus iron_ml_module_load(IronMlModule *m, IronMlInputArchive *a, char **message);

/* torch::nn::init */
enum {
    IRON_ML_NONLINEARITY_LINEAR = 0,
    IRON_ML_NONLINEARITY_CONV1D = 1,
    IRON_ML_NONLINEARITY_CONV2D = 2,
    IRON_ML_NONLINEARITY_CONV3D = 3,
    IRON_ML_NONLINEARITY_CONV_TRANSPOSE1D = 4,
    IRON_ML_NONLINEARITY_CONV_TRANSPOSE2D = 5,
    IRON_ML_NONLINEARITY_CONV_TRANSPOSE3D = 6,
    IRON_ML_NONLINEARITY_SIGMOID = 7,
    IRON_ML_NONLINEARITY_TANH = 8,
    IRON_ML_NONLINEARITY_RELU = 9,
    IRON_ML_NONLINEARITY_LEAKY_RELU = 10
};
enum { IRON_ML_FAN_IN = 0, IRON_ML_FAN_OUT = 1 };
enum {
    IRON_ML_INIT_CONSTANT = 0,
    IRON_ML_INIT_DIRAC = 1,
    IRON_ML_INIT_EYE = 2,
    IRON_ML_INIT_NORMAL = 3,
    IRON_ML_INIT_ONES = 4,
    IRON_ML_INIT_ORTHOGONAL = 5,
    IRON_ML_INIT_SPARSE = 6,
    IRON_ML_INIT_UNIFORM = 7,
    IRON_ML_INIT_KAIMING_NORMAL = 8,
    IRON_ML_INIT_KAIMING_UNIFORM = 9,
    IRON_ML_INIT_XAVIER_NORMAL = 10,
    IRON_ML_INIT_XAVIER_UNIFORM = 11,
    IRON_ML_INIT_ZEROS = 12
};
IRON_ML_API IronMlStatus iron_ml_init_calculate_gain(int32_t nonlinearity, double param, double *out,
                                                     char **message);
/* kind: IRON_ML_INIT_*; a and b are the kind's numbers (value, mean/std,
 * low/high, gain, sparsity/std, negative slope), mode IRON_ML_FAN_*. */
IRON_ML_API IronMlStatus iron_ml_init_apply(int32_t kind, const IronMlTensor *t, double a, double b,
                                            int32_t mode, int32_t nonlinearity, IronMlTensor **out,
                                            char **message);
/* torch::nn::utils */
IRON_ML_API IronMlStatus iron_ml_clip_grad_norm(IronMlTensor *const *params, int64_t n, double max_norm,
                                                double norm_type, int32_t error_if_nonfinite, double *total,
                                                char **message);
IRON_ML_API IronMlStatus iron_ml_clip_grad_value(IronMlTensor *const *params, int64_t n, double clip_value,
                                                 char **message);
IRON_ML_API IronMlStatus iron_ml_parameters_to_vector(IronMlTensor *const *params, int64_t n,
                                                      IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_vector_to_parameters(const IronMlTensor *vec, IronMlTensor *const *params,
                                                      int64_t n, char **message);

/* Built-in layers: upstream's Impl classes. The options are packed as
 * integers and floats in the order stdlib/ml_nn.iron writes them (a list
 * is its length, then its items; a list of floats has its length among
 * the integers; an optional value is a flag, then the value); forward
 * takes the layer's tensors (one, or input and target for a loss, or input
 * and states for a recurrent layer) and returns its results. */
enum {
    IRON_ML_LAYER_LINEAR = 0,
    IRON_ML_LAYER_CONV1D = 1,
    IRON_ML_LAYER_CONV2D = 2,
    IRON_ML_LAYER_CONV3D = 3,
    IRON_ML_LAYER_BATCH_NORM1D = 4,
    IRON_ML_LAYER_BATCH_NORM2D = 5,
    IRON_ML_LAYER_BATCH_NORM3D = 6,
    IRON_ML_LAYER_LAYER_NORM = 7,
    IRON_ML_LAYER_GROUP_NORM = 8,
    IRON_ML_LAYER_DROPOUT = 9,
    IRON_ML_LAYER_DROPOUT2D = 10,
    IRON_ML_LAYER_EMBEDDING = 11,
    IRON_ML_LAYER_RELU = 12,
    IRON_ML_LAYER_LEAKY_RELU = 13,
    IRON_ML_LAYER_GELU = 14,
    IRON_ML_LAYER_TANH = 15,
    IRON_ML_LAYER_SIGMOID = 16,
    IRON_ML_LAYER_SOFTMAX = 17,
    IRON_ML_LAYER_LOG_SOFTMAX = 18,
    IRON_ML_LAYER_IDENTITY = 19,
    IRON_ML_LAYER_FLATTEN = 20,
    IRON_ML_LAYER_MAX_POOL2D = 21,
    IRON_ML_LAYER_AVG_POOL2D = 22,
    IRON_ML_LAYER_LSTM = 23,
    IRON_ML_LAYER_GRU = 24,
    IRON_ML_LAYER_MSE_LOSS = 25,
    IRON_ML_LAYER_L1_LOSS = 26,
    IRON_ML_LAYER_CROSS_ENTROPY_LOSS = 27,
    IRON_ML_LAYER_NLL_LOSS = 28,
    IRON_ML_LAYER_BCE_WITH_LOGITS_LOSS = 29,
    IRON_ML_LAYER_MULTIHEAD_ATTENTION = 30,
    IRON_ML_LAYER_TRANSFORMER_ENCODER_LAYER = 31,
    IRON_ML_LAYER_TRANSFORMER_DECODER_LAYER = 32,
    IRON_ML_LAYER_TRANSFORMER_ENCODER = 33,
    IRON_ML_LAYER_TRANSFORMER_DECODER = 34,
    IRON_ML_LAYER_TRANSFORMER = 35,
    IRON_ML_LAYER_RNN = 36,
    IRON_ML_LAYER_RNN_CELL = 37,
    IRON_ML_LAYER_LSTM_CELL = 38,
    IRON_ML_LAYER_GRU_CELL = 39,
    IRON_ML_LAYER_CONV_TRANSPOSE1D = 40,
    IRON_ML_LAYER_CONV_TRANSPOSE2D = 41,
    IRON_ML_LAYER_CONV_TRANSPOSE3D = 42,
    IRON_ML_LAYER_FOLD = 43,
    IRON_ML_LAYER_UNFOLD = 44,
    IRON_ML_LAYER_UPSAMPLE = 45,
    IRON_ML_LAYER_PIXEL_SHUFFLE = 46,
    IRON_ML_LAYER_PIXEL_UNSHUFFLE = 47,
    IRON_ML_LAYER_UNFLATTEN = 48,
    IRON_ML_LAYER_ADAPTIVE_AVG_POOL1D = 49,
    IRON_ML_LAYER_ADAPTIVE_AVG_POOL2D = 50,
    IRON_ML_LAYER_ADAPTIVE_AVG_POOL3D = 51,
    IRON_ML_LAYER_ADAPTIVE_MAX_POOL1D = 52,
    IRON_ML_LAYER_ADAPTIVE_MAX_POOL2D = 53,
    IRON_ML_LAYER_ADAPTIVE_MAX_POOL3D = 54,
    IRON_ML_LAYER_AVG_POOL1D = 55,
    IRON_ML_LAYER_AVG_POOL3D = 56,
    IRON_ML_LAYER_MAX_POOL1D = 57,
    IRON_ML_LAYER_MAX_POOL3D = 58,
    IRON_ML_LAYER_MAX_UNPOOL1D = 59,
    IRON_ML_LAYER_MAX_UNPOOL2D = 60,
    IRON_ML_LAYER_MAX_UNPOOL3D = 61,
    IRON_ML_LAYER_LP_POOL1D = 62,
    IRON_ML_LAYER_LP_POOL2D = 63,
    IRON_ML_LAYER_LP_POOL3D = 64,
    IRON_ML_LAYER_FRACTIONAL_MAX_POOL2D = 65,
    IRON_ML_LAYER_FRACTIONAL_MAX_POOL3D = 66,
    IRON_ML_LAYER_REFLECTION_PAD1D = 67,
    IRON_ML_LAYER_REFLECTION_PAD2D = 68,
    IRON_ML_LAYER_REFLECTION_PAD3D = 69,
    IRON_ML_LAYER_REPLICATION_PAD1D = 70,
    IRON_ML_LAYER_REPLICATION_PAD2D = 71,
    IRON_ML_LAYER_REPLICATION_PAD3D = 72,
    IRON_ML_LAYER_ZERO_PAD1D = 73,
    IRON_ML_LAYER_ZERO_PAD2D = 74,
    IRON_ML_LAYER_ZERO_PAD3D = 75,
    IRON_ML_LAYER_CONSTANT_PAD1D = 76,
    IRON_ML_LAYER_CONSTANT_PAD2D = 77,
    IRON_ML_LAYER_CONSTANT_PAD3D = 78,
    IRON_ML_LAYER_INSTANCE_NORM1D = 79,
    IRON_ML_LAYER_INSTANCE_NORM2D = 80,
    IRON_ML_LAYER_INSTANCE_NORM3D = 81,
    IRON_ML_LAYER_LOCAL_RESPONSE_NORM = 82,
    IRON_ML_LAYER_CROSS_MAP_LRN2D = 83,
    IRON_ML_LAYER_ALPHA_DROPOUT = 84,
    IRON_ML_LAYER_FEATURE_ALPHA_DROPOUT = 85,
    IRON_ML_LAYER_DROPOUT3D = 86,
    IRON_ML_LAYER_EMBEDDING_BAG = 87,
    IRON_ML_LAYER_BILINEAR = 88,
    IRON_ML_LAYER_COSINE_SIMILARITY = 89,
    IRON_ML_LAYER_PAIRWISE_DISTANCE = 90,
    IRON_ML_LAYER_BCE_LOSS = 91,
    IRON_ML_LAYER_HUBER_LOSS = 92,
    IRON_ML_LAYER_SMOOTH_L1_LOSS = 93,
    IRON_ML_LAYER_KL_DIV_LOSS = 94,
    IRON_ML_LAYER_CTC_LOSS = 95,
    IRON_ML_LAYER_POISSON_NLL_LOSS = 96,
    IRON_ML_LAYER_COSINE_EMBEDDING_LOSS = 97,
    IRON_ML_LAYER_HINGE_EMBEDDING_LOSS = 98,
    IRON_ML_LAYER_MARGIN_RANKING_LOSS = 99,
    IRON_ML_LAYER_MULTI_MARGIN_LOSS = 100,
    IRON_ML_LAYER_MULTI_LABEL_MARGIN_LOSS = 101,
    IRON_ML_LAYER_MULTI_LABEL_SOFT_MARGIN_LOSS = 102,
    IRON_ML_LAYER_SOFT_MARGIN_LOSS = 103,
    IRON_ML_LAYER_TRIPLET_MARGIN_LOSS = 104,
    IRON_ML_LAYER_ADAPTIVE_LOG_SOFTMAX_WITH_LOSS = 105,
    IRON_ML_LAYER_ELU = 106,
    IRON_ML_LAYER_CELU = 107,
    IRON_ML_LAYER_SELU = 108,
    IRON_ML_LAYER_SILU = 109,
    IRON_ML_LAYER_MISH = 110,
    IRON_ML_LAYER_GLU = 111,
    IRON_ML_LAYER_PRELU = 112,
    IRON_ML_LAYER_RRELU = 113,
    IRON_ML_LAYER_RELU6 = 114,
    IRON_ML_LAYER_SOFTPLUS = 115,
    IRON_ML_LAYER_SOFTSIGN = 116,
    IRON_ML_LAYER_SOFTMIN = 117,
    IRON_ML_LAYER_SOFTMAX2D = 118,
    IRON_ML_LAYER_SOFTSHRINK = 119,
    IRON_ML_LAYER_HARDSHRINK = 120,
    IRON_ML_LAYER_HARDTANH = 121,
    IRON_ML_LAYER_TANHSHRINK = 122,
    IRON_ML_LAYER_LOG_SIGMOID = 123,
    IRON_ML_LAYER_THRESHOLD = 124,
    IRON_ML_LAYER_TRIPLET_MARGIN_WITH_DISTANCE_LOSS = 125,
    /* torch::nn::Functional around the identity. The function is Iron's
     * and is called there; the module is upstream's so that it is skipped
     * by save and load as upstream's is (is_serializable() is false). */
    IRON_ML_LAYER_FUNCTIONAL = 126
};
IRON_ML_API IronMlStatus iron_ml_layer_new(int32_t kind, const int64_t *ints, int64_t n_ints,
                                           const double *floats, int64_t n_floats,
                                           IronMlTensor *const *tensors, int64_t n_tensors,
                                           IronMlModule **out, char **message);
IRON_ML_API IronMlStatus iron_ml_layer_forward(IronMlModule *m, IronMlTensor *const *inputs, int64_t n,
                                               IronMlTensor ***out, int64_t *count, char **message);

/* A call of a layer with more than its tensors: a forward whose optional
 * tensors may be absent (NULL items of inputs) or that takes plain
 * arguments (ints, in the order stdlib/ml_nn.iron writes them), and the
 * other methods of a layer. The methods below IRON_ML_CALL_SQUARE_SUBSEQUENT_MASK
 * need a layer; from it on they are upstream's static functions and m is
 * NULL. */
enum {
    IRON_ML_CALL_FORWARD = 0,
    IRON_ML_CALL_FORWARD_WITH_INDICES = 1,
    IRON_ML_CALL_LOG_PROB = 2,
    IRON_ML_CALL_PREDICT = 3,
    IRON_ML_CALL_SQUARE_SUBSEQUENT_MASK = 4
};
IRON_ML_API IronMlStatus iron_ml_layer_call(IronMlModule *m, int32_t method,
                                            IronMlTensor *const *inputs, int64_t n,
                                            const int64_t *ints, int64_t n_ints,
                                            IronMlTensor ***out, int64_t *count, char **message);

/* ── Optimizers (stdlib/ml_optim.iron) ───────────────────────────────────────
 * upstream's torch::optim classes. The options are packed as numbers and
 * integers in the order stdlib/ml_optim.iron writes them. */
typedef struct IronMlOptimizer IronMlOptimizer;
typedef struct IronMlScheduler IronMlScheduler;

enum {
    IRON_ML_OPTIM_SGD = 0,
    IRON_ML_OPTIM_ADAM = 1,
    IRON_ML_OPTIM_ADAMW = 2,
    IRON_ML_OPTIM_ADAGRAD = 3,
    IRON_ML_OPTIM_RMSPROP = 4,
    IRON_ML_OPTIM_LBFGS = 5
};

/* A loss closure: evaluates the loss and returns a tensor handle the
 * bridge takes over (and releases), or NULL when it failed; its error is
 * the caller's to report, and the step returns IRON_ML_ERR_BACKEND with no
 * message. The
 * bridge calls it on the thread that called the step, during the step. */
typedef IronMlTensor *(*IronMlLossClosure)(void *ctx);

IRON_ML_API IronMlStatus iron_ml_optimizer_new(int32_t kind, IronMlTensor *const *params, int64_t n,
                                               const double *nums, int64_t n_nums,
                                               const int64_t *ints, int64_t n_ints,
                                               IronMlOptimizer **out, char **message);
IRON_ML_API void iron_ml_optimizer_release(IronMlOptimizer *o);
IRON_ML_API IronMlStatus iron_ml_optimizer_add_param_group(IronMlOptimizer *o,
                                                           IronMlTensor *const *params, int64_t n,
                                                           int32_t has_options, const double *nums,
                                                           int64_t n_nums, const int64_t *ints,
                                                           int64_t n_ints, char **message);
IRON_ML_API int64_t iron_ml_optimizer_group_count(IronMlOptimizer *o);
IRON_ML_API IronMlStatus iron_ml_optimizer_group_lr(IronMlOptimizer *o, int64_t g, double *out,
                                                    char **message);
IRON_ML_API IronMlStatus iron_ml_optimizer_set_group_lr(IronMlOptimizer *o, int64_t g, double lr,
                                                        char **message);
IRON_ML_API IronMlStatus iron_ml_optimizer_group_params(IronMlOptimizer *o, int64_t g,
                                                        IronMlTensor ***out, int64_t *count,
                                                        char **message);
IRON_ML_API IronMlStatus iron_ml_optimizer_zero_grad(IronMlOptimizer *o, int32_t set_to_none,
                                                     char **message);
IRON_ML_API IronMlStatus iron_ml_optimizer_step(IronMlOptimizer *o, char **message);
IRON_ML_API IronMlStatus iron_ml_optimizer_step_closure(IronMlOptimizer *o, IronMlLossClosure fn,
                                                        void *ctx, double *loss, char **message);
IRON_ML_API IronMlStatus iron_ml_optimizer_save(IronMlOptimizer *o, IronMlOutputArchive *a,
                                                char **message);
IRON_ML_API IronMlStatus iron_ml_optimizer_load(IronMlOptimizer *o, IronMlInputArchive *a,
                                                char **message);

IRON_ML_API IronMlStatus iron_ml_step_lr_new(IronMlOptimizer *o, int64_t step_size, double gamma,
                                             IronMlScheduler **out, char **message);
IRON_ML_API IronMlStatus iron_ml_plateau_new(IronMlOptimizer *o, int32_t max_mode, double factor,
                                             int64_t patience, double threshold,
                                             int32_t abs_threshold, int64_t cooldown,
                                             const double *min_lr, int64_t n_min_lr, double eps,
                                             IronMlScheduler **out, char **message);
IRON_ML_API void iron_ml_scheduler_release(IronMlScheduler *s);
IRON_ML_API IronMlStatus iron_ml_scheduler_step(IronMlScheduler *s, int32_t has_metric,
                                                double metric, char **message);

/* A gradient scaler (upstream torch.amp.GradScaler, which is Python only:
 * the bridge follows its algorithm, with the same ATen kernels for the
 * inf/NaN check, the unscaling and the scale update). device_type is the
 * scaler's device type; an enabled CUDA scaler needs CUDA
 * (IRON_ML_ERR_DEVICE). The scale and the growth tracker are made on the
 * device of the first tensor scale is given. step sets *stepped to 1 when
 * the optimizer stepped and to 0 when inf or NaN gradients skipped it.
 * update with has_new_scale fills the scale with new_scale. A disabled
 * scaler passes everything through: scale returns its input, step steps,
 * unscale and update do nothing. The misuses PyTorch refuses (unscale
 * twice or after step before update, step twice, no scale before unscale,
 * step or update, FP16 gradients) are errors that change nothing. */
typedef struct IronMlGradScaler IronMlGradScaler;
enum {
    IRON_ML_SCALER_SCALE           = 0,  /* f: the scale (synchronizes) */
    IRON_ML_SCALER_GROWTH_TRACKER  = 1,  /* i: clean steps since the last change (synchronizes) */
    IRON_ML_SCALER_GROWTH_FACTOR   = 2,  /* f */
    IRON_ML_SCALER_BACKOFF_FACTOR  = 3,  /* f */
    IRON_ML_SCALER_GROWTH_INTERVAL = 4,  /* i */
    IRON_ML_SCALER_ENABLED         = 5   /* i: 1 or 0 */
};
IRON_ML_API IronMlStatus iron_ml_grad_scaler_new(int32_t device_type, int64_t device_index,
                                                 double init_scale, double growth_factor,
                                                 double backoff_factor, int64_t growth_interval,
                                                 int32_t enabled, IronMlGradScaler **out,
                                                 char **message);
IRON_ML_API void iron_ml_grad_scaler_release(IronMlGradScaler *s);
IRON_ML_API IronMlStatus iron_ml_grad_scaler_scale(IronMlGradScaler *s, IronMlTensor *outputs,
                                                   IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_grad_scaler_unscale(IronMlGradScaler *s, IronMlOptimizer *o,
                                                     char **message);
IRON_ML_API IronMlStatus iron_ml_grad_scaler_step(IronMlGradScaler *s, IronMlOptimizer *o,
                                                  int32_t *stepped, char **message);
IRON_ML_API IronMlStatus iron_ml_grad_scaler_update(IronMlGradScaler *s, int32_t has_new_scale,
                                                    double new_scale, char **message);
/* One IRON_ML_SCALER_* field, in *f or *i as the field says. */
IRON_ML_API IronMlStatus iron_ml_grad_scaler_get(IronMlGradScaler *s, int32_t field, double *f,
                                                 int64_t *i, char **message);
/* Sets IRON_ML_SCALER_GROWTH_FACTOR, _BACKOFF_FACTOR (from f) or
 * _GROWTH_INTERVAL (from i), unchecked as upstream's setters; any other
 * field is ignored. */
IRON_ML_API void iron_ml_grad_scaler_set(IronMlGradScaler *s, int32_t field, double f, int64_t i);
/* Upstream load_state_dict of a non-empty state; does nothing on a
 * disabled scaler. */
IRON_ML_API IronMlStatus iron_ml_grad_scaler_load_state(IronMlGradScaler *s, double scale,
                                                        double growth_factor,
                                                        double backoff_factor,
                                                        int64_t growth_interval,
                                                        int64_t growth_tracker, char **message);

/* ── TorchScript (stdlib/ml_jit.iron) ────────────────────────────────────────
 * Upstream c10::IValue, the value a TorchScript method takes and returns,
 * and torch::jit::Module, a module loaded from a file torch.jit.save (or
 * C++ Module::save) wrote. Both are counted like tensor handles; a module
 * handle shares the module object it came from (a copy of upstream's
 * Module, which is a reference), and so do the handles named_children
 * gives. Lists and names are as elsewhere: arrays the caller frees with
 * iron_ml_ivalues_free / iron_ml_script_modules_free / iron_ml_handles_free,
 * names '\n'-joined in one string the caller frees. */
typedef struct IronMlIValue IronMlIValue;
typedef struct IronMlScriptModule IronMlScriptModule;
enum {
    IRON_ML_IVALUE_NONE   = 0,
    IRON_ML_IVALUE_BOOL   = 1,
    IRON_ML_IVALUE_INT    = 2,
    IRON_ML_IVALUE_DOUBLE = 3,
    IRON_ML_IVALUE_STRING = 4,
    IRON_ML_IVALUE_TENSOR = 5,
    IRON_ML_IVALUE_TUPLE  = 6,
    IRON_ML_IVALUE_LIST   = 7,
    IRON_ML_IVALUE_DICT   = 8,
    IRON_ML_IVALUE_OTHER  = 9   /* any other tag (an object, a device, ...) */
};
/* A value of kind NONE..TENSOR: i (Bool, Int), f (Double), s/s_len
 * (String) or t (Tensor, shared with the handle). */
IRON_ML_API IronMlStatus iron_ml_ivalue_new(int32_t kind, int64_t i, double f, const char *s,
                                            int64_t s_len, const IronMlTensor *t,
                                            IronMlIValue **out, char **message);
/* A tuple, or a list (one element type, as c10::List has: the unified
 * type of the items; an empty list is a list of tensors). */
IRON_ML_API IronMlStatus iron_ml_ivalue_new_sequence(int32_t kind, IronMlIValue *const *items,
                                                     int64_t n, IronMlIValue **out,
                                                     char **message);
/* A dict of n entries, in this order; the keys are strings, ints, doubles,
 * Bools or tensors of one type, the values of one unified type. */
IRON_ML_API IronMlStatus iron_ml_ivalue_new_dict(IronMlIValue *const *keys,
                                                 IronMlIValue *const *values, int64_t n,
                                                 IronMlIValue **out, char **message);
IRON_ML_API void    iron_ml_ivalue_release(IronMlIValue *v);
IRON_ML_API int32_t iron_ml_ivalue_kind(const IronMlIValue *v);
/* what 0: upstream tagKind() ("Tensor", "Tuple", "GenericDict", ...);
 * 1: the value as upstream prints it; 2: its TorchScript type
 * (type()->annotation_str()). The caller's (iron_ml_string_free); NULL
 * on failure. */
IRON_ML_API char   *iron_ml_ivalue_describe(const IronMlIValue *v, int32_t what);
/* The value of a want-kind value: a Bool or Int (*i), a Double (*f) or a
 * String (*s, the caller's, and its *s_len bytes); a value of another kind
 * is a TYPE error. */
IRON_ML_API IronMlStatus iron_ml_ivalue_scalar(const IronMlIValue *v, int32_t want, int64_t *i,
                                               double *f, char **s, int64_t *s_len,
                                               char **message);
IRON_ML_API IronMlStatus iron_ml_ivalue_tensor(const IronMlIValue *v, IronMlTensor **out,
                                               char **message);
/* The elements of a tuple or a list. */
IRON_ML_API IronMlStatus iron_ml_ivalue_elements(const IronMlIValue *v, IronMlIValue ***out,
                                                 int64_t *count, char **message);
/* The entries of a dict in its order: keys and values arrays of *count. */
IRON_ML_API IronMlStatus iron_ml_ivalue_dict_items(const IronMlIValue *v, IronMlIValue ***keys,
                                                   IronMlIValue ***values, int64_t *count,
                                                   char **message);
IRON_ML_API void iron_ml_ivalues_free(IronMlIValue **items);

/* upstream torch::jit::load(path, device): device_type < 0 puts every
 * tensor where it was saved. The archive's stored records are checked
 * against their checksums first, as for MlInputArchive. */
IRON_ML_API IronMlStatus iron_ml_script_load(const char *path, int64_t path_len,
                                             int32_t device_type, int64_t device_index,
                                             IronMlScriptModule **out, char **message);
IRON_ML_API void iron_ml_script_release(IronMlScriptModule *m);
/* upstream run_method(name, inputs...) (forward is a method): the
 * inputs are borrowed. */
IRON_ML_API IronMlStatus iron_ml_script_run_method(IronMlScriptModule *m, const char *name,
                                                   int64_t name_len, IronMlIValue *const *inputs,
                                                   int64_t n, IronMlIValue **out, char **message);
/* The module's methods ('\n'-joined, the caller's), upstream
 * get_methods(). */
IRON_ML_API IronMlStatus iron_ml_script_method_names(IronMlScriptModule *m, char **names,
                                                     char **message);
/* upstream attr(name): *out NULL with IRON_ML_OK when try_ is set and the
 * module has no such attribute (hasattr). */
IRON_ML_API IronMlStatus iron_ml_script_attr(IronMlScriptModule *m, const char *name,
                                             int64_t name_len, int32_t try_, IronMlIValue **out,
                                             char **message);
/* upstream setattr(name, v): an existing attribute, of a type v fits. */
IRON_ML_API IronMlStatus iron_ml_script_setattr(IronMlScriptModule *m, const char *name,
                                                int64_t name_len, const IronMlIValue *v,
                                                char **message);
/* upstream named_parameters(recurse) or named_buffers(recurse). */
IRON_ML_API IronMlStatus iron_ml_script_named_tensors(IronMlScriptModule *m, int32_t buffers,
                                                      int32_t recurse, char **names,
                                                      IronMlTensor ***out, int64_t *count,
                                                      char **message);
/* upstream named_children(), or with recurse named_modules() without the
 * module itself. */
IRON_ML_API IronMlStatus iron_ml_script_named_children(IronMlScriptModule *m, int32_t recurse,
                                                       char **names, IronMlScriptModule ***out,
                                                       int64_t *count, char **message);
IRON_ML_API void iron_ml_script_modules_free(IronMlScriptModule **items);
IRON_ML_API IronMlStatus iron_ml_script_train(IronMlScriptModule *m, int32_t on, char **message);
IRON_ML_API int32_t iron_ml_script_is_training(IronMlScriptModule *m);
/* PyTorch's Module.to: every parameter and buffer to a device, the floating
 * point and complex ones to an element type (one of those; upstream's C++
 * to(dtype) converts integer tensors too), and their gradients with them. */
IRON_ML_API IronMlStatus iron_ml_script_to(IronMlScriptModule *m, int32_t has_device,
                                           int32_t device_type, int64_t device_index,
                                           int32_t has_dtype, int32_t dtype, char **message);
/* upstream save(path), written as the archives are (a temporary file
 * renamed over the target, every write checked). */
IRON_ML_API IronMlStatus iron_ml_script_save(IronMlScriptModule *m, const char *path,
                                             int64_t path_len, char **message);
/* A new module made from m: upstream clone(), deepcopy() (the copy's
 * parameters are leaves that require gradients as m's do),
 * torch::jit::freeze(m) (m in evaluation mode) or
 * torch::jit::optimize_for_inference(m) (of a frozen copy). */
enum {
    IRON_ML_SCRIPT_CLONE                  = 0,
    IRON_ML_SCRIPT_DEEPCOPY               = 1,
    IRON_ML_SCRIPT_FREEZE                 = 2,
    IRON_ML_SCRIPT_OPTIMIZE_FOR_INFERENCE = 3
};
IRON_ML_API IronMlStatus iron_ml_script_transform(IronMlScriptModule *m, int32_t what,
                                                  IronMlScriptModule **out, char **message);
/* The module's class (upstream type()->name()->qualifiedName()), the
 * caller's; NULL on failure. */
IRON_ML_API char *iron_ml_script_type_name(IronMlScriptModule *m);
/* upstream torch::jit::getGraphExecutorOptimize / setGraphExecutorOptimize:
 * whether TorchScript's executor optimizes (and fuses) a method after its
 * first runs. Process-wide; on by default. */
IRON_ML_API int32_t iron_ml_graph_executor_optimize(void);
IRON_ML_API void    iron_ml_set_graph_executor_optimize(int32_t on);
/* A value torch.save wrote in Python (the zip format of PyTorch 1.6 and
 * later), or torch::pickle_save in C++: upstream torch::pickle_load, with
 * the device of torch.load's map_location (device_type < 0 keeps every
 * tensor where it was saved). The stored records are checked against
 * their checksums first, as for MlInputArchive. */
IRON_ML_API IronMlStatus iron_ml_pickle_load(const char *path, int64_t path_len, int32_t device_type,
                                             int64_t device_index, IronMlIValue **out, char **message);
/* upstream torch::pickle_save(v), written as the archives are (a temporary
 * file renamed over the target, every write checked): torch.load reads it
 * in Python. */
IRON_ML_API IronMlStatus iron_ml_pickle_save(const IronMlIValue *v, const char *path, int64_t path_len,
                                             char **message);

/* ── Data (stdlib/ml_data.iron) ──────────────────────────────────────────────
 * upstream's torch::data samplers and MNIST reader. The data loader is
 * Iron code; the bridge only draws indices and reads files. */
typedef struct IronMlSampler IronMlSampler;

enum {
    IRON_ML_SAMPLER_SEQUENTIAL = 0,
    IRON_ML_SAMPLER_RANDOM = 1,
    IRON_ML_SAMPLER_DISTRIBUTED_RANDOM = 2,
    IRON_ML_SAMPLER_DISTRIBUTED_SEQUENTIAL = 3
};

/* replicas, rank and allow_duplicates apply to the distributed kinds. */
IRON_ML_API IronMlStatus iron_ml_sampler_new(int32_t kind, int64_t size, int64_t replicas, int64_t rank,
                                             int32_t allow_duplicates, IronMlSampler **out,
                                             char **message);
IRON_ML_API void iron_ml_sampler_release(IronMlSampler *s);
IRON_ML_API IronMlStatus iron_ml_sampler_reset(IronMlSampler *s, int32_t has_size, int64_t size,
                                               char **message);
/* The next batch of at most batch_size indices into out (cap entries);
 * *count is 0 at the end of the epoch. */
IRON_ML_API IronMlStatus iron_ml_sampler_next(IronMlSampler *s, int64_t batch_size, int64_t *out,
                                              int64_t cap, int64_t *count, char **message);
IRON_ML_API IronMlStatus iron_ml_sampler_set_epoch(IronMlSampler *s, int64_t epoch, char **message);
IRON_ML_API IronMlStatus iron_ml_sampler_save(IronMlSampler *s, IronMlOutputArchive *a, char **message);
IRON_ML_API IronMlStatus iron_ml_sampler_load(IronMlSampler *s, IronMlInputArchive *a, char **message);
/* upstream datasets::MNIST(root, train ? kTrain : kTest): its images and
 * targets tensors. */
IRON_ML_API IronMlStatus iron_ml_mnist_load(const char *root, int64_t root_len, int32_t train,
                                            IronMlTensor **images, IronMlTensor **targets,
                                            char **message);

#include "iron_ml_ops_abi.h"

#ifdef __cplusplus
}
#endif

#endif /* IRON_ML_ABI_H */
