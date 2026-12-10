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
 * IRON_ML_ABI_VERSION changes whenever a declaration below changes in a
 * way an existing caller or bridge would misread: the compiler refuses a
 * backend package built for another version, and the shim checks the
 * loaded bridge again before the first tensor is made. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IRON_ML_ABI_VERSION 1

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
    IRON_ML_DTYPE_OTHER   = -1,
    IRON_ML_DTYPE_FLOAT32 = 0,
    IRON_ML_DTYPE_FLOAT64 = 1
};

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

/* ── Devices ─────────────────────────────────────────────────────────── */

/* 1 when LibTorch can use a CUDA device (a CUDA backend with a driver and
 * at least one device); always 0 in a CPU backend. */
IRON_ML_API int32_t      iron_ml_cuda_is_available(void);
IRON_ML_API int64_t      iron_ml_cuda_device_count(void);
/* The driver's name of CUDA device `index` ("NVIDIA GeForce RTX 4080"),
 * owned by the caller (iron_ml_string_free). */
IRON_ML_API IronMlStatus iron_ml_cuda_device_name(int64_t index, char **name, char **message);
/* Wait for the work queued on a device (a no-op on the CPU). */
IRON_ML_API IronMlStatus iron_ml_synchronize(int32_t device_type, int64_t device_index,
                                             char **message);
/* Seed every generator LibTorch uses (upstream torch::manual_seed). */
IRON_ML_API void         iron_ml_manual_seed(uint64_t seed);

/* ── Handles ─────────────────────────────────────────────────────────── */

IRON_ML_API void iron_ml_tensor_retain(IronMlTensor *t);
IRON_ML_API void iron_ml_tensor_release(IronMlTensor *t);

/* ── Construction ────────────────────────────────────────────────────── */

/* A Float64 tensor of the given sizes holding a copy of `values` (count
 * must equal the product of the sizes) on the given device. */
IRON_ML_API IronMlStatus iron_ml_tensor_from_f64(const double *values, int64_t count,
                                                 const int64_t *sizes, int64_t ndim,
                                                 int32_t device_type, int64_t device_index,
                                                 IronMlTensor **out, char **message);

/* Uniform random values in [0, 1) of the given sizes, element type and
 * device (upstream torch::rand). */
IRON_ML_API IronMlStatus iron_ml_rand(const int64_t *sizes, int64_t ndim, int32_t dtype,
                                      int32_t device_type, int64_t device_index,
                                      IronMlTensor **out, char **message);

/* ── Inspection (cannot fail) ────────────────────────────────────────── */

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

/* The single value of a one-element tensor, converted to double. */
IRON_ML_API IronMlStatus iron_ml_tensor_item_f64(const IronMlTensor *t, double *out,
                                                 char **message);
/* Every element in row-major order of the logical sizes, converted to
 * double, into out[0 .. count); count must equal numel. */
IRON_ML_API IronMlStatus iron_ml_tensor_copy_f64(const IronMlTensor *t, double *out,
                                                 int64_t count, char **message);

/* ── Autograd ────────────────────────────────────────────────────────── */

IRON_ML_API IronMlStatus iron_ml_tensor_set_requires_grad(IronMlTensor *t, int32_t flag,
                                                          char **message);
IRON_ML_API IronMlStatus iron_ml_tensor_backward(const IronMlTensor *t, char **message);
/* The accumulated gradient: a new handle, or *out = NULL with IRON_ML_OK
 * when the gradient is undefined. */
IRON_ML_API IronMlStatus iron_ml_tensor_grad(const IronMlTensor *t, IronMlTensor **out,
                                             char **message);

/* ── Operations: each returns a new handle in *out ───────────────────── */

IRON_ML_API IronMlStatus iron_ml_mul_tensor(const IronMlTensor *a, const IronMlTensor *b,
                                            IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_mul_scalar(const IronMlTensor *a, double b,
                                            IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_add_tensor(const IronMlTensor *a, const IronMlTensor *b,
                                            IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_add_scalar(const IronMlTensor *a, double b,
                                            IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_matmul(const IronMlTensor *a, const IronMlTensor *b,
                                        IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_pow_scalar(const IronMlTensor *a, double exponent,
                                            IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_square(const IronMlTensor *a, IronMlTensor **out,
                                        char **message);
IRON_ML_API IronMlStatus iron_ml_sum(const IronMlTensor *a, IronMlTensor **out,
                                     char **message);
/* A view sharing a's storage with dimensions dim0 and dim1 swapped. */
IRON_ML_API IronMlStatus iron_ml_transpose(const IronMlTensor *a, int64_t dim0, int64_t dim1,
                                           IronMlTensor **out, char **message);
/* A copy of the data (upstream Tensor::clone). */
IRON_ML_API IronMlStatus iron_ml_clone(const IronMlTensor *a, IronMlTensor **out,
                                       char **message);
/* The same data outside the autograd graph (upstream Tensor::detach). */
IRON_ML_API IronMlStatus iron_ml_detach(const IronMlTensor *a, IronMlTensor **out,
                                        char **message);
IRON_ML_API IronMlStatus iron_ml_sub_tensor(const IronMlTensor *a, const IronMlTensor *b,
                                            IronMlTensor **out, char **message);
IRON_ML_API IronMlStatus iron_ml_abs(const IronMlTensor *a, IronMlTensor **out,
                                     char **message);
/* The largest element, as a zero-dimensional tensor. */
IRON_ML_API IronMlStatus iron_ml_max(const IronMlTensor *a, IronMlTensor **out,
                                     char **message);
IRON_ML_API IronMlStatus iron_ml_mean(const IronMlTensor *a, IronMlTensor **out,
                                      char **message);
/* The tensor on another device (upstream Tensor::to(Device)); the same
 * tensor when it is already there. */
IRON_ML_API IronMlStatus iron_ml_to_device(const IronMlTensor *a, int32_t device_type,
                                           int64_t device_index, IronMlTensor **out,
                                           char **message);
/* The tensor converted to another element type (Tensor::to(ScalarType)). */
IRON_ML_API IronMlStatus iron_ml_to_dtype(const IronMlTensor *a, int32_t dtype,
                                          IronMlTensor **out, char **message);
/* |a - b| <= atol + rtol * |b| elementwise (upstream Tensor::allclose):
 * *out is 1 or 0. */
IRON_ML_API IronMlStatus iron_ml_allclose(const IronMlTensor *a, const IronMlTensor *b,
                                          double rtol, double atol, int32_t *out,
                                          char **message);

#ifdef __cplusplus
}
#endif

#endif /* IRON_ML_ABI_H */
