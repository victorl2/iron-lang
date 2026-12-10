/* iron_ml.c -- stdlib/ml.iron's native side: Iron values to the bridge's
 * C ABI (iron_ml_abi.h) and back. Compiled only into programs that import
 * ml, which link the backend package's bridge library. */

#include "iron_ml.h"
#include "iron_ml_abi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AS_TENSOR(h) ((IronMlTensor *)(intptr_t)(h))
#define HANDLE(t)    ((int64_t)(intptr_t)(t))

static Iron_String str_c(const char *s) {
    return iron_string_from_cstr(s ? s : "", s ? strlen(s) : 0);
}

/* Takes the bridge's message (owned) into an Iron string. */
static Iron_String take_message(char *message) {
    Iron_String s = str_c(message);
    iron_ml_string_free(message);
    return s;
}

static Iron_MlHandleResult handle_result(IronMlStatus st, IronMlTensor *t, char *message) {
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(t) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

/* A bridge of another ABI version: every value it returns may be misread,
 * so no tensor is made with it. Checked before the first tensor; every
 * other tensor descends from one made by from_floats. */
static bool abi_matches(char **message) {
    int32_t got = iron_ml_abi_version();
    if (got == IRON_ML_ABI_VERSION) return true;
    char buf[200];
    snprintf(buf, sizeof(buf),
             "the ml backend implements bridge ABI %d, this program needs %d: "
             "rebuild the backend with lib/ml/build_backend.sh",
             (int)got, IRON_ML_ABI_VERSION);
    size_t n = strlen(buf);
    char *m = (char *)malloc(n + 1);
    if (m) memcpy(m, buf, n + 1);
    *message = m;
    return false;
}

void Iron_mlnative_tensor_release(int64_t h) {
    iron_ml_tensor_release(AS_TENSOR(h));
}

Iron_MlHandleResult Iron_mlnative_from_floats(Iron_List_double values, Iron_List_int64_t sizes,
                                              int64_t device_type, int64_t device_index) {
    char *message = NULL;
    if (!abi_matches(&message)) {
        Iron_MlHandleResult r = { 0, IRON_ML_ERR_BACKEND, str_c(message) };
        free(message);
        return r;
    }
    IronMlTensor *t = NULL;
    IronMlStatus st = iron_ml_tensor_from_f64(values.items, values.count, sizes.items, sizes.count,
                                              (int32_t)device_type, device_index, &t, &message);
    return handle_result(st, t, message);
}

int64_t Iron_mlnative_dim(int64_t h) { return iron_ml_tensor_dim(AS_TENSOR(h)); }

int64_t Iron_mlnative_numel(int64_t h) { return iron_ml_tensor_numel(AS_TENSOR(h)); }

static Iron_List_int64_t dims_list(int64_t h, bool strides) {
    const IronMlTensor *t = AS_TENSOR(h);
    int64_t n = strides ? iron_ml_tensor_strides(t, NULL, 0) : iron_ml_tensor_sizes(t, NULL, 0);
    Iron_List_int64_t out = Iron_List_int64_t_create_with_capacity(n > 0 ? n : 1);
    if (n > 0) {
        if (strides) iron_ml_tensor_strides(t, out.items, n);
        else iron_ml_tensor_sizes(t, out.items, n);
        out.count = n;
    }
    return out;
}

Iron_List_int64_t Iron_mlnative_sizes(int64_t h) { return dims_list(h, false); }

Iron_List_int64_t Iron_mlnative_strides(int64_t h) { return dims_list(h, true); }

int64_t Iron_mlnative_storage_offset(int64_t h) {
    return iron_ml_tensor_storage_offset(AS_TENSOR(h));
}

bool Iron_mlnative_is_contiguous(int64_t h) {
    return iron_ml_tensor_is_contiguous(AS_TENSOR(h)) != 0;
}

bool Iron_mlnative_is_alias_of(int64_t a, int64_t b) {
    return iron_ml_tensor_is_alias_of(AS_TENSOR(a), AS_TENSOR(b)) != 0;
}

int64_t Iron_mlnative_device_index(int64_t h) {
    return iron_ml_tensor_device_index(AS_TENSOR(h));
}

Iron_String Iron_mlnative_dtype_name(int64_t h) {
    return str_c(iron_ml_tensor_dtype_name(AS_TENSOR(h)));
}

Iron_MlFloatResult Iron_mlnative_item(int64_t h) {
    char *message = NULL;
    double value = 0.0;
    IronMlStatus st = iron_ml_tensor_item_f64(AS_TENSOR(h), &value, &message);
    Iron_MlFloatResult r;
    r.v0 = st == IRON_ML_OK ? value : 0.0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlFloatsResult Iron_mlnative_to_floats(int64_t h) {
    char *message = NULL;
    const IronMlTensor *t = AS_TENSOR(h);
    int64_t n = iron_ml_tensor_numel(t);
    Iron_MlFloatsResult r;
    r.v0 = Iron_List_double_create_with_capacity(n > 0 ? n : 1);
    IronMlStatus st = iron_ml_tensor_copy_f64(t, r.v0.items, n, &message);
    r.v0.count = st == IRON_ML_OK ? n : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

bool Iron_mlnative_requires_grad(int64_t h) {
    return iron_ml_tensor_requires_grad(AS_TENSOR(h)) != 0;
}

static Iron_MlStatusResult status_result(IronMlStatus st, char *message) {
    Iron_MlStatusResult r;
    r.v0 = st;
    r.v1 = take_message(message);
    return r;
}

Iron_MlStatusResult Iron_mlnative_set_requires_grad(int64_t h, bool flag) {
    char *message = NULL;
    IronMlStatus st = iron_ml_tensor_set_requires_grad(AS_TENSOR(h), flag ? 1 : 0, &message);
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_backward(int64_t h) {
    char *message = NULL;
    IronMlStatus st = iron_ml_tensor_backward(AS_TENSOR(h), &message);
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_grad(int64_t h) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = iron_ml_tensor_grad(AS_TENSOR(h), &t, &message);
    return handle_result(st, t, message);
}

#define BINARY_TENSOR(name, fn)                                               \
    Iron_MlHandleResult Iron_mlnative_##name(int64_t a, int64_t b) {           \
        char *message = NULL;                                                 \
        IronMlTensor *t = NULL;                                               \
        IronMlStatus st = fn(AS_TENSOR(a), AS_TENSOR(b), &t, &message);       \
        return handle_result(st, t, message);                                 \
    }

#define BINARY_SCALAR(name, fn)                                               \
    Iron_MlHandleResult Iron_mlnative_##name(int64_t a, double b) {            \
        char *message = NULL;                                                 \
        IronMlTensor *t = NULL;                                               \
        IronMlStatus st = fn(AS_TENSOR(a), b, &t, &message);                  \
        return handle_result(st, t, message);                                 \
    }

#define UNARY(name, fn)                                                       \
    Iron_MlHandleResult Iron_mlnative_##name(int64_t a) {                      \
        char *message = NULL;                                                 \
        IronMlTensor *t = NULL;                                               \
        IronMlStatus st = fn(AS_TENSOR(a), &t, &message);                     \
        return handle_result(st, t, message);                                 \
    }

BINARY_TENSOR(mul_tensor, iron_ml_mul_tensor)
BINARY_SCALAR(mul_scalar, iron_ml_mul_scalar)
BINARY_TENSOR(add_tensor, iron_ml_add_tensor)
BINARY_SCALAR(add_scalar, iron_ml_add_scalar)
BINARY_TENSOR(matmul, iron_ml_matmul)
BINARY_SCALAR(pow_scalar, iron_ml_pow_scalar)
UNARY(square, iron_ml_square)
UNARY(sum, iron_ml_sum)
UNARY(clone, iron_ml_clone)
UNARY(detach, iron_ml_detach)
BINARY_TENSOR(sub_tensor, iron_ml_sub_tensor)
UNARY(abs, iron_ml_abs)
UNARY(max, iron_ml_max)
UNARY(mean, iron_ml_mean)

Iron_MlHandleResult Iron_mlnative_to_device(int64_t a, int64_t device_type, int64_t device_index) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = iron_ml_to_device(AS_TENSOR(a), (int32_t)device_type, device_index, &t,
                                        &message);
    return handle_result(st, t, message);
}

Iron_MlHandleResult Iron_mlnative_to_dtype(int64_t a, int64_t dtype) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = iron_ml_to_dtype(AS_TENSOR(a), (int32_t)dtype, &t, &message);
    return handle_result(st, t, message);
}

Iron_MlBoolResult Iron_mlnative_allclose(int64_t a, int64_t b, double rtol, double atol) {
    char *message = NULL;
    int32_t same = 0;
    IronMlStatus st = iron_ml_allclose(AS_TENSOR(a), AS_TENSOR(b), rtol, atol, &same, &message);
    Iron_MlBoolResult r;
    r.v0 = st == IRON_ML_OK && same;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlHandleResult Iron_mlnative_rand(Iron_List_int64_t sizes, int64_t dtype,
                                       int64_t device_type, int64_t device_index) {
    char *message = NULL;
    if (!abi_matches(&message)) {
        Iron_MlHandleResult r = { 0, IRON_ML_ERR_BACKEND, str_c(message) };
        free(message);
        return r;
    }
    IronMlTensor *t = NULL;
    IronMlStatus st = iron_ml_rand(sizes.items, sizes.count, (int32_t)dtype, (int32_t)device_type,
                                   device_index, &t, &message);
    return handle_result(st, t, message);
}

int64_t Iron_mlnative_device_type(int64_t h) { return iron_ml_tensor_device_type(AS_TENSOR(h)); }

int64_t Iron_mlnative_dtype(int64_t h) { return iron_ml_tensor_dtype(AS_TENSOR(h)); }

bool Iron_mlnative_cuda_is_available(void) { return iron_ml_cuda_is_available() != 0; }

int64_t Iron_mlnative_cuda_device_count(void) { return iron_ml_cuda_device_count(); }

Iron_MlStringResult Iron_mlnative_cuda_device_name(int64_t index) {
    char *message = NULL;
    char *name = NULL;
    IronMlStatus st = iron_ml_cuda_device_name(index, &name, &message);
    Iron_MlStringResult r;
    r.v0 = take_message(name);
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlStatusResult Iron_mlnative_synchronize(int64_t device_type, int64_t device_index) {
    char *message = NULL;
    IronMlStatus st = iron_ml_synchronize((int32_t)device_type, device_index, &message);
    return status_result(st, message);
}

void Iron_mlnative_manual_seed(int64_t seed) { iron_ml_manual_seed((uint64_t)seed); }

Iron_String Iron_mlnative_backend_kind(void) { return str_c(iron_ml_backend_kind()); }

Iron_MlHandleResult Iron_mlnative_transpose(int64_t a, int64_t dim0, int64_t dim1) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = iron_ml_transpose(AS_TENSOR(a), dim0, dim1, &t, &message);
    return handle_result(st, t, message);
}

Iron_String Iron_mlnative_backend_version(void) {
    return str_c(iron_ml_backend_version());
}

int64_t Iron_mlnative_abi_version(void) { return iron_ml_abi_version(); }

int64_t Iron_mlnative_live_tensors(void) { return iron_ml_live_tensors(); }
