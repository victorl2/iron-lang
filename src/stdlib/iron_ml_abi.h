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
 * loaded bridge again before the first tensor is made. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IRON_ML_ABI_VERSION 3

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
/* Wait for the work queued on a device (a no-op on the CPU). */
IRON_ML_API IronMlStatus iron_ml_synchronize(int32_t device_type, int64_t device_index,
                                             char **message);
/* Seed every generator LibTorch uses (upstream torch::manual_seed). */
IRON_ML_API void         iron_ml_manual_seed(uint64_t seed);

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

/* The upstream operators, one entry per generated overload. */
#include "iron_ml_ops_abi.h"

#ifdef __cplusplus
}
#endif

#endif /* IRON_ML_ABI_H */
