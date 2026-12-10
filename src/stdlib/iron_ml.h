#ifndef IRON_ML_H
#define IRON_ML_H

/* iron_ml.h -- the native entry points behind stdlib/ml.iron.
 *
 * Each Iron_mlnative_* function implements a bodyless `MlNative.*`
 * declaration of ml.iron and calls the bridge through iron_ml_abi.h. The
 * structs mirror the Iron tuples those declarations return (Int ->
 * int64_t, Float -> double, Bool -> bool, String -> Iron_String, [Float]
 * -> Iron_List_double, [Int] -> Iron_List_int64_t). Generated C declares
 * the same types itself; the two only agree on layout.
 *
 * A handle is a bridge IronMlTensor pointer carried through Iron as Int.
 * A status is 0 on success or an IRON_ML_ERR_* code, with the message of
 * the failure; on success the message is empty. Lists and strings passed
 * in are borrowed; results are owned by the caller. */

#include <stdbool.h>
#include <stdint.h>

#include "runtime/iron_runtime.h"

typedef struct { int64_t v0; int64_t v1; Iron_String v2; } Iron_MlHandleResult;
typedef struct { double v0; int64_t v1; Iron_String v2; } Iron_MlFloatResult;
typedef struct { Iron_List_double v0; int64_t v1; Iron_String v2; } Iron_MlFloatsResult;
typedef struct { int64_t v0; Iron_String v1; } Iron_MlStatusResult;
typedef struct { bool v0; int64_t v1; Iron_String v2; } Iron_MlBoolResult;
typedef struct { Iron_String v0; int64_t v1; Iron_String v2; } Iron_MlStringResult;

void                Iron_mlnative_tensor_release(int64_t h);
Iron_MlHandleResult Iron_mlnative_from_floats(Iron_List_double values, Iron_List_int64_t sizes,
                                              int64_t device_type, int64_t device_index);
int64_t             Iron_mlnative_dim(int64_t h);
int64_t             Iron_mlnative_numel(int64_t h);
Iron_List_int64_t   Iron_mlnative_sizes(int64_t h);
Iron_List_int64_t   Iron_mlnative_strides(int64_t h);
int64_t             Iron_mlnative_storage_offset(int64_t h);
bool                Iron_mlnative_is_contiguous(int64_t h);
bool                Iron_mlnative_is_alias_of(int64_t a, int64_t b);
int64_t             Iron_mlnative_device_index(int64_t h);
Iron_String         Iron_mlnative_dtype_name(int64_t h);
Iron_MlFloatResult  Iron_mlnative_item(int64_t h);
Iron_MlFloatsResult Iron_mlnative_to_floats(int64_t h);
bool                Iron_mlnative_requires_grad(int64_t h);
Iron_MlStatusResult Iron_mlnative_set_requires_grad(int64_t h, bool flag);
Iron_MlStatusResult Iron_mlnative_backward(int64_t h);
Iron_MlHandleResult Iron_mlnative_grad(int64_t h);
Iron_MlHandleResult Iron_mlnative_mul_tensor(int64_t a, int64_t b);
Iron_MlHandleResult Iron_mlnative_mul_scalar(int64_t a, double b);
Iron_MlHandleResult Iron_mlnative_add_tensor(int64_t a, int64_t b);
Iron_MlHandleResult Iron_mlnative_add_scalar(int64_t a, double b);
Iron_MlHandleResult Iron_mlnative_matmul(int64_t a, int64_t b);
Iron_MlHandleResult Iron_mlnative_pow_scalar(int64_t a, double exponent);
Iron_MlHandleResult Iron_mlnative_square(int64_t a);
Iron_MlHandleResult Iron_mlnative_sum(int64_t a);
Iron_MlHandleResult Iron_mlnative_transpose(int64_t a, int64_t dim0, int64_t dim1);
Iron_MlHandleResult Iron_mlnative_clone(int64_t a);
Iron_MlHandleResult Iron_mlnative_detach(int64_t a);
Iron_MlHandleResult Iron_mlnative_sub_tensor(int64_t a, int64_t b);
Iron_MlHandleResult Iron_mlnative_abs(int64_t a);
Iron_MlHandleResult Iron_mlnative_max(int64_t a);
Iron_MlHandleResult Iron_mlnative_mean(int64_t a);
Iron_MlHandleResult Iron_mlnative_to_device(int64_t a, int64_t device_type, int64_t device_index);
Iron_MlHandleResult Iron_mlnative_to_dtype(int64_t a, int64_t dtype);
Iron_MlBoolResult   Iron_mlnative_allclose(int64_t a, int64_t b, double rtol, double atol);
Iron_MlHandleResult Iron_mlnative_rand(Iron_List_int64_t sizes, int64_t dtype,
                                       int64_t device_type, int64_t device_index);
int64_t             Iron_mlnative_device_type(int64_t h);
int64_t             Iron_mlnative_dtype(int64_t h);
bool                Iron_mlnative_cuda_is_available(void);
int64_t             Iron_mlnative_cuda_device_count(void);
Iron_MlStringResult Iron_mlnative_cuda_device_name(int64_t index);
Iron_MlStatusResult Iron_mlnative_synchronize(int64_t device_type, int64_t device_index);
void                Iron_mlnative_manual_seed(int64_t seed);
Iron_String         Iron_mlnative_backend_kind(void);
Iron_String         Iron_mlnative_backend_version(void);
int64_t             Iron_mlnative_abi_version(void);
int64_t             Iron_mlnative_live_tensors(void);

#endif /* IRON_ML_H */
