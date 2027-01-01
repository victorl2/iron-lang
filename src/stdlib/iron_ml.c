/* iron_ml.c -- stdlib/ml.iron's native side: Iron values to the bridge's
 * C ABI (iron_ml_abi.h) and back. Compiled only into programs that import
 * ml, which link the backend package's bridge library. */

#include "iron_ml.h"
#include "iron_ml_abi.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AS_TENSOR(h)    ((IronMlTensor *)(intptr_t)(h))
#define AS_GENERATOR(h) ((IronMlGenerator *)(intptr_t)(h))
#define HANDLE(t)       ((int64_t)(intptr_t)(t))

static Iron_String str_c(const char *s) {
    return iron_string_from_cstr(s ? s : "", s ? strlen(s) : 0);
}

/* The reason abi_refused gives, on the thread it was asked on. */
static _Thread_local char t_abi_message[300];

/* Takes the bridge's message (owned) into an Iron string. */
static Iron_String take_message(char *message) {
    Iron_String s = str_c(message);
    /* Nothing to free (a refused call leaves every slot empty) is not a
     * call into the bridge either. */
    if (message && message != t_abi_message) iron_ml_string_free(message);
    return s;
}

/* The same for a string the bridge gives with its length: it may hold zero
 * bytes, which end what str_c reads. */
static Iron_String take_bytes(char *bytes, int64_t len) {
    if (!bytes) return str_c(NULL);
    Iron_String s = iron_string_from_cstr(bytes, (size_t)len);
    iron_ml_string_free(bytes);
    return s;
}

static Iron_MlHandleResult handle_result(IronMlStatus st, IronMlTensor *t, char *message) {
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(t) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

/* n handles (any of them NULL for an undefined result) into an Iron list;
 * the handles become the list's. */
static Iron_MlHandlesResult handles_result(IronMlStatus st, IronMlTensor *const *t, int64_t n,
                                           char *message) {
    Iron_MlHandlesResult r;
    r.v0 = Iron_List_int64_t_create_with_capacity(n > 0 ? n : 1);
    if (st == IRON_ML_OK) {
        for (int64_t i = 0; i < n; i++) r.v0.items[i] = HANDLE(t[i]);
        r.v0.count = n;
    }
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

static Iron_MlStatusResult status_result(IronMlStatus st, char *message) {
    Iron_MlStatusResult r;
    r.v0 = st;
    r.v1 = take_message(message);
    return r;
}

static Iron_MlBoolResult bool_result(IronMlStatus st, int32_t v, char *message) {
    Iron_MlBoolResult r;
    r.v0 = st == IRON_ML_OK && v != 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

static Iron_MlHandleResult int_result(IronMlStatus st, int64_t v, char *message) {
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? v : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

static Iron_MlFloatResult float_result(IronMlStatus st, double v, char *message) {
    Iron_MlFloatResult r;
    r.v0 = st == IRON_ML_OK ? v : 0.0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

static Iron_MlScalarResult scalar_result(IronMlStatus st, IronMlScalar v, char *message) {
    Iron_MlScalarResult r;
    r.v0 = st == IRON_ML_OK ? v.kind : 0;
    r.v1 = st == IRON_ML_OK ? v.i : 0;
    r.v2 = st == IRON_ML_OK ? v.f : 0.0;
    r.v3 = st;
    r.v4 = take_message(message);
    return r;
}

/* A mixed tuple result: n handles (the list's afterwards) and k elements'
 * sizes and number values. */
static Iron_MlMixedResult mixed_result(IronMlStatus st, IronMlTensor *const *t, int64_t n,
                                       const int64_t *sizes, const double *floats,
                                       const int64_t *ints, int64_t k, char *message) {
    Iron_MlMixedResult r;
    r.v0 = Iron_List_int64_t_create_with_capacity(n > 0 ? n : 1);
    if (st == IRON_ML_OK) {
        for (int64_t i = 0; i < n; i++) r.v0.items[i] = HANDLE(t[i]);
        r.v0.count = n;
    }
    r.v1 = Iron_List_int64_t_create_with_capacity(k);
    r.v2 = Iron_List_double_create_with_capacity(k);
    r.v3 = Iron_List_int64_t_create_with_capacity(k);
    if (st == IRON_ML_OK) {
        for (int64_t i = 0; i < k; i++) {
            r.v1.items[i] = sizes[i];
            r.v2.items[i] = floats[i];
            r.v3.items[i] = ints[i];
        }
        r.v1.count = r.v2.count = r.v3.count = k;
    }
    r.v4 = st;
    r.v5 = take_message(message);
    return r;
}

/* A bridge of another ABI version, or one built from another generated
 * operator table: every value it returns may be misread, so nothing is
 * asked of it. Every entry below and in iron_ml_ops_glue.h that reports a
 * status asks abi_refused first and returns its error instead of calling
 * the bridge; the answer is found once per process. The entries without a
 * status (a size, a mode, a release) are not gated: a program does
 * nothing with the bridge without a tensor, a generator, a module, an
 * archive or a guard, and each of those comes from a gated entry
 * (tests/integration/ml/faults, check_abi_gate.py). */
static _Atomic int s_abi_state; /* 0 not asked yet, 1 matches, 2 refused */

static bool abi_refused_slow(char **message) {
    int32_t got = iron_ml_abi_version();
    const char *ops = got == IRON_ML_ABI_VERSION ? iron_ml_ops_digest() : "";
    if (got == IRON_ML_ABI_VERSION && strcmp(ops, IRON_ML_OPS_DIGEST) == 0) {
        atomic_store_explicit(&s_abi_state, 1, memory_order_relaxed);
        return false;
    }
    atomic_store_explicit(&s_abi_state, 2, memory_order_relaxed);
    snprintf(t_abi_message, sizeof(t_abi_message),
             "the ml backend implements bridge ABI %d (operators %s), this program needs %d "
             "(operators %s): reinstall the backend with `iron ml install --force`",
             (int)got, ops, IRON_ML_ABI_VERSION, IRON_ML_OPS_DIGEST);
    *message = t_abi_message;
    return true;
}

/* True, with the reason in *message, when the bridge must not be called.
 * The message is this thread's and is not freed (take_message knows it). */
static inline bool abi_refused(char **message) {
    if (atomic_load_explicit(&s_abi_state, memory_order_relaxed) == 1) return false;
    return abi_refused_slow(message);
}

/* The status of a bridge call, or of the refusal to make it. */
#define ABI_GATED(call) (abi_refused(&message) ? IRON_ML_ERR_BACKEND : (call))

void Iron_mlnative_tensor_release(int64_t h) {
    iron_ml_tensor_release(AS_TENSOR(h));
}

static Iron_MlHandleResult from_data(const void *values, int64_t count, int32_t host_type,
                                     Iron_List_int64_t sizes, int64_t device_type,
                                     int64_t device_index) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_from_data(values, count, host_type, sizes.items, sizes.count,
                                               (int32_t)device_type, device_index, &t, &message));
    return handle_result(st, t, message);
}

Iron_MlHandleResult Iron_mlnative_from_floats(Iron_List_double values, Iron_List_int64_t sizes,
                                              int64_t device_type, int64_t device_index) {
    return from_data(values.items, values.count, IRON_ML_DTYPE_FLOAT64, sizes, device_type,
                     device_index);
}

Iron_MlHandleResult Iron_mlnative_from_float32s(Iron_List_float values, Iron_List_int64_t sizes,
                                                int64_t device_type, int64_t device_index) {
    return from_data(values.items, values.count, IRON_ML_DTYPE_FLOAT32, sizes, device_type,
                     device_index);
}

Iron_MlHandleResult Iron_mlnative_from_ints(Iron_List_int64_t values, Iron_List_int64_t sizes,
                                            int64_t device_type, int64_t device_index) {
    return from_data(values.items, values.count, IRON_ML_DTYPE_INT64, sizes, device_type,
                     device_index);
}

Iron_MlHandleResult Iron_mlnative_from_bools(Iron_List_bool values, Iron_List_int64_t sizes,
                                             int64_t device_type, int64_t device_index) {
    return from_data(values.items, values.count, IRON_ML_DTYPE_BOOL, sizes, device_type,
                     device_index);
}

Iron_MlHandleResult Iron_mlnative_generator_new(int64_t device_type, int64_t device_index,
                                                int64_t seed) {
    char *message = NULL;
    IronMlGenerator *g = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_generator_new((int32_t)device_type, device_index, (uint64_t)seed,
                                            &g, &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(g) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_generator_release(int64_t g) { iron_ml_generator_release(AS_GENERATOR(g)); }

int64_t Iron_mlnative_generator_seed(int64_t g) {
    return (int64_t)iron_ml_generator_seed(AS_GENERATOR(g));
}

bool Iron_mlnative_defined(int64_t h) { return iron_ml_tensor_defined(AS_TENSOR(h)) != 0; }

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

#define COPY_DATA(name, rtype, list, host_type)                                \
    rtype Iron_mlnative_to_##name(int64_t h) {                                   \
        char *message = NULL;                                                    \
        const IronMlTensor *t = AS_TENSOR(h);                                    \
        int64_t n = iron_ml_tensor_numel(t);                                     \
        rtype r;                                                                 \
        r.v0 = list##_create_with_capacity(n > 0 ? n : 1);                       \
        IronMlStatus st = ABI_GATED(iron_ml_tensor_copy_data(t, host_type, r.v0.items, n,  \
                                                   &message));                    \
        r.v0.count = st == IRON_ML_OK ? n : 0;                                   \
        r.v1 = st;                                                               \
        r.v2 = take_message(message);                                            \
        return r;                                                                \
    }

COPY_DATA(floats, Iron_MlFloatsResult, Iron_List_double, IRON_ML_DTYPE_FLOAT64)
COPY_DATA(float32s, Iron_MlFloat32sResult, Iron_List_float, IRON_ML_DTYPE_FLOAT32)
COPY_DATA(ints, Iron_MlIntsResult, Iron_List_int64_t, IRON_ML_DTYPE_INT64)
COPY_DATA(bools, Iron_MlBoolsResult, Iron_List_bool, IRON_ML_DTYPE_BOOL)

Iron_MlViewResult Iron_mlnative_host_view(int64_t h, int64_t host_type) {
    char *message = NULL;
    IronMlTensor *view = NULL;
    int64_t data = 0;
    int32_t copied = 0;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_host_view(AS_TENSOR(h), (int32_t)host_type, &view, &data,
                                               &copied, &message));
    Iron_MlViewResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(view) : 0;
    r.v1 = st == IRON_ML_OK ? data : 0;
    r.v2 = copied != 0;
    r.v3 = st;
    r.v4 = take_message(message);
    return r;
}

/* Element i of a host view's storage (Iron checks i against the count). */
double  Iron_mlnative_view_float(int64_t data, int64_t i) { return ((const double *)(intptr_t)data)[i]; }
float   Iron_mlnative_view_float32(int64_t data, int64_t i) { return ((const float *)(intptr_t)data)[i]; }
int64_t Iron_mlnative_view_int(int64_t data, int64_t i) { return ((const int64_t *)(intptr_t)data)[i]; }
bool    Iron_mlnative_view_bool(int64_t data, int64_t i) { return ((const bool *)(intptr_t)data)[i]; }

bool Iron_mlnative_requires_grad(int64_t h) {
    return iron_ml_tensor_requires_grad(AS_TENSOR(h)) != 0;
}

Iron_MlStatusResult Iron_mlnative_backward(int64_t h) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_backward(AS_TENSOR(h), &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_grad(int64_t h) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_grad(AS_TENSOR(h), &t, &message));
    return handle_result(st, t, message);
}

Iron_MlHandleResult Iron_mlnative_to_device(int64_t a, int64_t device_type, int64_t device_index) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_to_device(AS_TENSOR(a), (int32_t)device_type, device_index, &t,
                                        &message));
    return handle_result(st, t, message);
}

int64_t Iron_mlnative_device_type(int64_t h) { return iron_ml_tensor_device_type(AS_TENSOR(h)); }

int64_t Iron_mlnative_dtype(int64_t h) { return iron_ml_tensor_dtype(AS_TENSOR(h)); }

bool Iron_mlnative_cuda_is_available(void) { return iron_ml_cuda_is_available() != 0; }

int64_t Iron_mlnative_cuda_device_count(void) { return iron_ml_cuda_device_count(); }

Iron_MlStringResult Iron_mlnative_cuda_device_name(int64_t index) {
    char *message = NULL;
    char *name = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_cuda_device_name(index, &name, &message));
    Iron_MlStringResult r;
    r.v0 = take_message(name);
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlStatusResult Iron_mlnative_synchronize(int64_t device_type, int64_t device_index) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_synchronize((int32_t)device_type, device_index, &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_cuda_memory_stat(int64_t device_type, int64_t device_index,
                                                   int64_t stat) {
    char *message = NULL;
    int64_t bytes = 0;
    IronMlStatus st = ABI_GATED(iron_ml_cuda_memory_stat((int32_t)device_type, device_index,
                                                         (int32_t)stat, &bytes, &message));
    return int_result(st, bytes, message);
}

Iron_MlStatusResult Iron_mlnative_cuda_reset_peak_memory_stats(int64_t device_type,
                                                               int64_t device_index) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_cuda_reset_peak_memory_stats((int32_t)device_type,
                                                                     device_index, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_cuda_empty_cache(void) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_cuda_empty_cache(&message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_manual_seed(int64_t seed) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_manual_seed((uint64_t)seed, &message));
    return status_result(st, message);
}

bool Iron_mlnative_cuda_work_started(void) { return iron_ml_cuda_work_started() != 0; }

bool Iron_mlnative_cudnn_is_available(void) { return iron_ml_cudnn_is_available() != 0; }

int64_t Iron_mlnative_cudnn_version(void) { return iron_ml_cudnn_version(); }

Iron_MlStatusResult Iron_mlnative_set_deterministic_algorithms(bool on, bool warn_only) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_set_deterministic_algorithms(on ? 1 : 0, warn_only ? 1 : 0, &message));
    return status_result(st, message);
}

bool Iron_mlnative_deterministic_algorithms(void) { return iron_ml_deterministic_algorithms() != 0; }

bool Iron_mlnative_deterministic_algorithms_warn_only(void) {
    return iron_ml_deterministic_algorithms_warn_only() != 0;
}

Iron_MlStatusResult Iron_mlnative_flag_set(int64_t flag, bool on) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_flag_set((int32_t)flag, on ? 1 : 0, &message));
    return status_result(st, message);
}

int64_t Iron_mlnative_flag(int64_t flag) { return iron_ml_flag((int32_t)flag); }

Iron_MlStatusResult Iron_mlnative_set_float32_matmul_precision(int64_t precision) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_set_float32_matmul_precision((int32_t)precision, &message));
    return status_result(st, message);
}

int64_t Iron_mlnative_float32_matmul_precision(void) { return iron_ml_float32_matmul_precision(); }

Iron_MlStatusResult Iron_mlnative_set_num_threads(int64_t n) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_set_num_threads(n, &message));
    return status_result(st, message);
}

int64_t Iron_mlnative_num_threads(void) { return iron_ml_num_threads(); }

Iron_MlStatusResult Iron_mlnative_set_num_interop_threads(int64_t n) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_set_num_interop_threads(n, &message));
    return status_result(st, message);
}

int64_t Iron_mlnative_num_interop_threads(void) { return iron_ml_num_interop_threads(); }

Iron_String Iron_mlnative_backend_kind(void) { return str_c(iron_ml_backend_kind()); }

Iron_String Iron_mlnative_backend_version(void) {
    return str_c(iron_ml_backend_version());
}

int64_t Iron_mlnative_abi_version(void) { return iron_ml_abi_version(); }

int64_t Iron_mlnative_live_tensors(void) { return iron_ml_live_tensors(); }

/* ── ml_autograd.iron ────────────────────────────────────────────────── */

#define AS_GUARD(h)   ((IronMlGuard *)(intptr_t)(h))
#define AS_OUT_ARC(h) ((IronMlOutputArchive *)(intptr_t)(h))
#define AS_IN_ARC(h)  ((IronMlInputArchive *)(intptr_t)(h))
#define STR_ARG(s)    iron_string_data_p(&(s)), iron_string_len_p(&(s))

Iron_MlStatusResult Iron_mlnative_backward_with(int64_t h, int64_t gradient, int64_t retain_graph,
                                                bool create_graph, Iron_List_int64_t inputs) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_backward_with(AS_TENSOR(h), AS_TENSOR(gradient),
                                                   (int32_t)retain_graph, create_graph ? 1 : 0,
                                                   (IronMlTensor *const *)inputs.items,
                                                   inputs.count, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_set_grad(int64_t h, int64_t g) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_set_grad(AS_TENSOR(h), AS_TENSOR(g), &message));
    return status_result(st, message);
}

Iron_MlNameResult Iron_mlnative_grad_fn_name(int64_t h) {
    char *name = iron_ml_tensor_grad_fn_name(AS_TENSOR(h));
    Iron_MlNameResult r;
    r.v0 = name != NULL;
    r.v1 = take_message(name);
    return r;
}

Iron_MlHandlesResult Iron_mlnative_autograd_grad(Iron_List_int64_t outputs, Iron_List_int64_t inputs,
                                                 Iron_List_int64_t grad_outputs, int64_t retain_graph,
                                                 bool create_graph, bool allow_unused) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_autograd_grad(
        (IronMlTensor *const *)outputs.items, outputs.count, (IronMlTensor *const *)inputs.items,
        inputs.count, (IronMlTensor *const *)grad_outputs.items, grad_outputs.count,
        (int32_t)retain_graph, create_graph ? 1 : 0, allow_unused ? 1 : 0, &items, &message));
    Iron_MlHandlesResult r = handles_result(st, items, st == IRON_ML_OK ? inputs.count : 0, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

bool Iron_mlnative_grad_mode_enabled(void) { return iron_ml_grad_mode_enabled() != 0; }
void Iron_mlnative_grad_mode_set(bool on) { iron_ml_grad_mode_set(on ? 1 : 0); }
bool Iron_mlnative_inference_mode_enabled(void) { return iron_ml_inference_mode_enabled() != 0; }
bool Iron_mlnative_anomaly_mode_enabled(void) { return iron_ml_anomaly_mode_enabled() != 0; }
void Iron_mlnative_anomaly_mode_set(bool on, bool check_nan) {
    iron_ml_anomaly_mode_set(on ? 1 : 0, check_nan ? 1 : 0);
}

/* A guard has no error to return (MlNoGradGuard.new() is the guard), and
 * one that was not made would leave the mode as it was, gradients on under
 * a no-grad guard, with nothing to show for it: that stops the program.
 * The bridge makes none only when it is out of memory. */
int64_t Iron_mlnative_guard_new(int64_t kind, bool on) {
    char *message = NULL;
    IronMlGuard *g = abi_refused(&message) ? NULL : iron_ml_guard_new((int32_t)kind, on ? 1 : 0);
    if (!g) {
        char buf[400];
        snprintf(buf, sizeof(buf), "ml: the mode guard could not be made: %s",
                 message ? message : "the ml backend is out of memory");
        Iron_assert(false, str_c(buf));
    }
    return HANDLE(g);
}

void Iron_mlnative_guard_release(int64_t g) { iron_ml_guard_release(AS_GUARD(g)); }

Iron_MlHandleResult Iron_mlnative_autocast_guard_new(int64_t device_type, bool has_dtype, int64_t dtype,
                                                     bool enabled, bool has_cache, bool cache_enabled) {
    char *message = NULL;
    IronMlGuard *g = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_autocast_guard_new((int32_t)device_type, has_dtype ? 1 : 0, (int32_t)dtype,
                                                           enabled ? 1 : 0, has_cache ? 1 : 0,
                                                           cache_enabled ? 1 : 0, &g, &message));
    Iron_MlHandleResult r;
    r.v0 = HANDLE(g);
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

bool Iron_mlnative_autocast_enabled(int64_t device_type) {
    return iron_ml_autocast_enabled((int32_t)device_type) != 0;
}

int64_t Iron_mlnative_autocast_dtype(int64_t device_type) { return iron_ml_autocast_dtype((int32_t)device_type); }

bool Iron_mlnative_autocast_cache_enabled(void) { return iron_ml_autocast_cache_enabled() != 0; }

Iron_MlStatusResult Iron_mlnative_set_cublas_workspace_config(Iron_String config) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_set_cublas_workspace_config(STR_ARG(config), &message));
    return status_result(st, message);
}

Iron_String Iron_mlnative_cublas_workspace_config(void) {
    return take_message(iron_ml_cublas_workspace_config());
}

/* Hooks and custom functions: an Iron `func(Int) -> Int` the bridge calls
 * as an IronMlCallbackFn. A kept one is a retained copy of the closure,
 * released by the bridge, on whatever thread frees the autograd node. The
 * thread may be one the Iron runtime did not start (LibTorch's device
 * threads), so it is adopted before any Iron code runs on it. */
static int64_t callback_call(void *ctx, int64_t arg) {
    if (!iron_thread_adopt()) {
        /* -1 is what the bridge takes for a failure (iron_ml_abi.h): with
         * any other value the reported error is dropped, and a hook's 0
         * means "keep the gradient". */
        static const char msg[] = "could not register callback thread cleanup";
        iron_ml_callback_fail(IRON_ML_ERR_BACKEND, msg, sizeof msg - 1);
        return -1;
    }
    Iron_Closure *c = (Iron_Closure *)ctx;
    int64_t (*fn)(void *, int64_t);
    memcpy(&fn, &c->fn, sizeof fn);
    return fn(c->env, arg);
}

static void callback_release(void *ctx) {
    Iron_Closure *c = (Iron_Closure *)ctx;
    iron_closure_release(*c);
    free(c);
}

static Iron_Closure *callback_keep(Iron_Closure c) {
    Iron_Closure *k = (Iron_Closure *)malloc(sizeof *k);
    if (!k) return NULL;
    iron_closure_retain(c);
    *k = c;
    return k;
}

void Iron_mlnative_callback_fail(int64_t code, Iron_String message) {
    iron_ml_callback_fail((int32_t)code, STR_ARG(message));
}

Iron_MlHandleResult Iron_mlnative_register_hook(int64_t t, Iron_Closure hook) {
    char *message = NULL;
    int64_t id = -1;
    IronMlStatus st;
    Iron_Closure *k = callback_keep(hook);
    if (!k) {
        st = IRON_ML_ERR_OUT_OF_MEMORY;
    } else {
        /* The bridge owns k from its call on; a refused call is not made. */
        if (abi_refused(&message)) callback_release(k);
        st = ABI_GATED(iron_ml_tensor_register_hook(AS_TENSOR(t), callback_call, k, callback_release, &id, &message));
    }
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? id : -1;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlStatusResult Iron_mlnative_remove_hook(int64_t t, int64_t id) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_remove_hook(AS_TENSOR(t), id, &message));
    return status_result(st, message);
}

#define AS_NODE(h) ((IronMlNode *)(intptr_t)(h))

static Iron_MlHandleResult hook_result(IronMlStatus st, int64_t id, char *message) {
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? id : -1;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlHandleResult Iron_mlnative_grad_fn(int64_t t) {
    char *message = NULL;
    IronMlNode *n = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_grad_fn(AS_TENSOR(t), &n, &message));
    Iron_MlHandleResult r;
    r.v0 = (int64_t)(intptr_t)n;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_node_release(int64_t n) { iron_ml_node_release(AS_NODE(n)); }

Iron_String Iron_mlnative_node_name(int64_t n) { return take_message(iron_ml_node_name(AS_NODE(n))); }

Iron_MlHandlesResult Iron_mlnative_node_next_functions(int64_t n) {
    char *message = NULL;
    IronMlNode **items = NULL;
    int64_t count = 0;
    IronMlStatus st = ABI_GATED(iron_ml_node_next_functions(AS_NODE(n), &items, &count, &message));
    Iron_MlHandlesResult r;
    r.v0 = Iron_List_int64_t_create_with_capacity(count > 0 ? count : 1);
    if (st == IRON_ML_OK) {
        for (int64_t i = 0; i < count; i++) r.v0.items[i] = HANDLE(items[i]);
        r.v0.count = count;
    }
    r.v1 = st;
    r.v2 = take_message(message);
    if (items) iron_ml_nodes_free(items);
    return r;
}

/* As register_hook: the bridge owns k from its call on, and a refused call
 * is not made. */
Iron_MlHandleResult Iron_mlnative_node_register_hook(int64_t n, bool post, Iron_Closure hook) {
    char *message = NULL;
    int64_t id = -1;
    Iron_Closure *k = callback_keep(hook);
    if (!k) return hook_result(IRON_ML_ERR_OUT_OF_MEMORY, -1, NULL);
    if (abi_refused(&message)) callback_release(k);
    IronMlStatus st = ABI_GATED(iron_ml_node_register_hook(AS_NODE(n), post ? 1 : 0, callback_call, k,
                                                           callback_release, &id, &message));
    return hook_result(st, id, message);
}

Iron_MlStatusResult Iron_mlnative_node_remove_hook(int64_t n, bool post, int64_t id) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_node_remove_hook(AS_NODE(n), post ? 1 : 0, id, &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_register_post_accumulate_grad_hook(int64_t t, Iron_Closure hook) {
    char *message = NULL;
    int64_t id = -1;
    Iron_Closure *k = callback_keep(hook);
    if (!k) return hook_result(IRON_ML_ERR_OUT_OF_MEMORY, -1, NULL);
    if (abi_refused(&message)) callback_release(k);
    IronMlStatus st = ABI_GATED(iron_ml_tensor_register_post_accumulate_grad_hook(
        AS_TENSOR(t), callback_call, k, callback_release, &id, &message));
    return hook_result(st, id, message);
}

Iron_MlStatusResult Iron_mlnative_remove_post_accumulate_grad_hook(int64_t t, int64_t id) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_tensor_remove_post_accumulate_grad_hook(AS_TENSOR(t), id, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_queue_callback(Iron_Closure callback) {
    char *message = NULL;
    Iron_Closure *k = callback_keep(callback);
    if (!k) return status_result(IRON_ML_ERR_OUT_OF_MEMORY, NULL);
    if (abi_refused(&message)) callback_release(k);
    IronMlStatus st = ABI_GATED(iron_ml_queue_callback(callback_call, k, callback_release, &message));
    return status_result(st, message);
}

/* forward runs during the call: it is borrowed, not kept. */
Iron_MlHandlesResult Iron_mlnative_function_apply(Iron_Closure forward, Iron_Closure backward,
                                                  Iron_List_int64_t inputs) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st;
    Iron_Closure *k = callback_keep(backward);
    if (!k) {
        st = IRON_ML_ERR_OUT_OF_MEMORY;
    } else {
        /* The bridge owns k from its call on; a refused call is not made. */
        if (abi_refused(&message)) callback_release(k);
        st = ABI_GATED(iron_ml_function_apply(callback_call, &forward, callback_call, k, callback_release,
                                    (IronMlTensor *const *)inputs.items, inputs.count, &items, &n,
                                    &message));
    }
    Iron_MlHandlesResult r = handles_result(st, items, n, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

#define AS_CALL(h) ((IronMlFunctionCall *)(intptr_t)(h))

Iron_MlHandlesResult Iron_mlnative_call_inputs(int64_t c) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_call_inputs(AS_CALL(c), &items, &n, &message));
    Iron_MlHandlesResult r = handles_result(st, items, n, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

Iron_MlHandlesResult Iron_mlnative_call_outputs(int64_t c) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_call_outputs(AS_CALL(c), &items, &n, &message));
    Iron_MlHandlesResult r = handles_result(st, items, n, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

Iron_MlStatusResult Iron_mlnative_call_set_results(int64_t c, Iron_List_int64_t items) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_call_set_results(AS_CALL(c), (IronMlTensor *const *)items.items, items.count,
                                               &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_call_save_for_backward(int64_t c, Iron_List_int64_t items) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_call_save_for_backward(AS_CALL(c), (IronMlTensor *const *)items.items,
                                                     items.count, &message));
    return status_result(st, message);
}

Iron_MlHandlesResult Iron_mlnative_call_saved(int64_t c) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_call_saved(AS_CALL(c), &items, &n, &message));
    Iron_MlHandlesResult r = handles_result(st, items, n, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

Iron_MlStatusResult Iron_mlnative_call_mark_dirty(int64_t c, Iron_List_int64_t items) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_call_mark_dirty(AS_CALL(c), (IronMlTensor *const *)items.items, items.count,
                                              &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_call_mark_non_differentiable(int64_t c, Iron_List_int64_t items) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_call_mark_non_differentiable(AS_CALL(c), (IronMlTensor *const *)items.items,
                                                           items.count, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_call_set_materialize_grads(int64_t c, bool on) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_call_set_materialize_grads(AS_CALL(c), on ? 1 : 0, &message));
    return status_result(st, message);
}

Iron_MlBoolResult Iron_mlnative_call_needs_input_grad(int64_t c, int64_t i) {
    char *message = NULL;
    int32_t v = 0;
    IronMlStatus st = ABI_GATED(iron_ml_call_needs_input_grad(AS_CALL(c), i, &v, &message));
    return bool_result(st, v, message);
}

Iron_MlStatusResult Iron_mlnative_call_set_data(int64_t c, Iron_String key, int64_t kind, int64_t i, double f,
                                                Iron_String s) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_call_set_data(AS_CALL(c), STR_ARG(key), (int32_t)kind, i, f, STR_ARG(s),
                                            &message));
    return status_result(st, message);
}

/* (Int, Float, String, code, message); code -1 when the key holds no
 * value of the kind asked for. */
Iron_MlValueResult Iron_mlnative_call_data(int64_t c, Iron_String key, int64_t want) {
    char *message = NULL;
    int32_t kind = IRON_ML_DATA_NONE;
    int64_t i = 0;
    double f = 0.0;
    char *s = NULL;
    int64_t s_len = 0;
    IronMlStatus st = ABI_GATED(iron_ml_call_data(AS_CALL(c), STR_ARG(key), (int32_t)want, &kind, &i, &f, &s, &s_len,
                                        &message));
    Iron_MlValueResult r;
    r.v0 = i;
    r.v1 = f;
    r.v2 = take_bytes(s, s_len);
    r.v3 = st == IRON_ML_OK && kind == IRON_ML_DATA_NONE ? -1 : st;
    r.v4 = take_message(message);
    return r;
}

/* ── ml_serialize.iron ───────────────────────────────────────────────── */

Iron_MlHandleResult Iron_mlnative_output_archive_new(void) {
    char *message = NULL;
    IronMlOutputArchive *a = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_output_archive_new(&a, &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(a) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_output_archive_release(int64_t a) { iron_ml_output_archive_release(AS_OUT_ARC(a)); }

Iron_MlStatusResult Iron_mlnative_output_archive_write_tensor(int64_t a, Iron_String key, int64_t t,
                                                              bool is_buffer) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_output_archive_write_tensor(AS_OUT_ARC(a), STR_ARG(key), AS_TENSOR(t),
                                                          is_buffer ? 1 : 0, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_output_archive_write_archive(int64_t a, Iron_String key,
                                                               int64_t child) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_output_archive_write_archive(AS_OUT_ARC(a), STR_ARG(key),
                                                           AS_OUT_ARC(child), &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_output_archive_write_value(int64_t a, Iron_String key, int64_t kind,
                                                             int64_t i, double f, Iron_String s) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_output_archive_write_value(AS_OUT_ARC(a), STR_ARG(key), (int32_t)kind,
                                                         i, f, STR_ARG(s), &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_output_archive_save_to(int64_t a, Iron_String path) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_output_archive_save_to(AS_OUT_ARC(a), STR_ARG(path), &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_input_archive_load(Iron_String path, int64_t device_type,
                                                     int64_t device_index) {
    char *message = NULL;
    IronMlInputArchive *a = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_input_archive_load(STR_ARG(path), (int32_t)device_type, device_index,
                                                 &a, &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(a) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_input_archive_release(int64_t a) { iron_ml_input_archive_release(AS_IN_ARC(a)); }

Iron_MlStringResult Iron_mlnative_input_archive_keys(int64_t a) {
    char *message = NULL;
    char *keys = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_input_archive_keys(AS_IN_ARC(a), &keys, &message));
    Iron_MlStringResult r;
    r.v0 = take_message(keys);
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlHandleResult Iron_mlnative_input_archive_read_tensor(int64_t a, Iron_String key,
                                                            bool is_buffer, bool try_) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_input_archive_read_tensor(AS_IN_ARC(a), STR_ARG(key), is_buffer ? 1 : 0,
                                                        try_ ? 1 : 0, &t, &message));
    return handle_result(st, t, message);
}

Iron_MlHandleResult Iron_mlnative_input_archive_read_archive(int64_t a, Iron_String key) {
    char *message = NULL;
    IronMlInputArchive *child = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_input_archive_read_archive(AS_IN_ARC(a), STR_ARG(key), &child,
                                                         &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(child) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlValueResult Iron_mlnative_input_archive_read_value(int64_t a, Iron_String key, int64_t kind) {
    char *message = NULL;
    int64_t i = 0;
    double f = 0.0;
    char *s = NULL;
    int64_t s_len = 0;
    IronMlStatus st = ABI_GATED(iron_ml_input_archive_read_value(AS_IN_ARC(a), STR_ARG(key), (int32_t)kind,
                                                       &i, &f, &s, &s_len, &message));
    Iron_MlValueResult r;
    r.v0 = st == IRON_ML_OK ? i : 0;
    r.v1 = st == IRON_ML_OK ? f : 0.0;
    r.v2 = take_bytes(s, s_len);
    r.v3 = st;
    r.v4 = take_message(message);
    return r;
}

Iron_MlStatusResult Iron_mlnative_save_tensors(Iron_List_int64_t handles, Iron_String path) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_save_tensors((IronMlTensor *const *)handles.items, handles.count,
                                           STR_ARG(path), &message));
    return status_result(st, message);
}

Iron_MlHandlesResult Iron_mlnative_load_tensors(Iron_String path) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_load_tensors(STR_ARG(path), &items, &n, &message));
    Iron_MlHandlesResult r = handles_result(st, items, n, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

/* The generated operator entries (src/stdlib/ml_ops.iron). */
/* ── ml_nn.iron ──────────────────────────────────────────────────────── */

#define AS_MODULE(h) ((IronMlModule *)(intptr_t)(h))

static Iron_MlNamedHandlesResult named_result(IronMlStatus st, void *const *items, int64_t n,
                                              char *names, char *message) {
    Iron_MlNamedHandlesResult r;
    r.v0 = Iron_List_int64_t_create_with_capacity(n > 0 ? n : 1);
    if (st == IRON_ML_OK) {
        for (int64_t i = 0; i < n; i++) r.v0.items[i] = (int64_t)(intptr_t)items[i];
        r.v0.count = n;
    }
    r.v1 = take_message(names);
    r.v2 = st;
    r.v3 = take_message(message);
    return r;
}

Iron_MlHandleResult Iron_mlnative_module_new(Iron_String name) {
    char *message = NULL;
    IronMlModule *m = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_new(STR_ARG(name), &m, &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(m) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_module_release(int64_t m) { iron_ml_module_release(AS_MODULE(m)); }

Iron_String Iron_mlnative_module_name(int64_t m) { return take_message(iron_ml_module_name(AS_MODULE(m))); }

Iron_String Iron_mlnative_module_describe(int64_t m) {
    return take_message(iron_ml_module_describe(AS_MODULE(m)));
}

Iron_MlHandleResult Iron_mlnative_module_register_parameter(int64_t m, Iron_String name, int64_t t,
                                                           bool requires_grad) {
    char *message = NULL;
    IronMlTensor *out = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_register_parameter(AS_MODULE(m), STR_ARG(name), AS_TENSOR(t),
                                                        requires_grad ? 1 : 0, &out, &message));
    return handle_result(st, out, message);
}

Iron_MlHandleResult Iron_mlnative_module_register_buffer(int64_t m, Iron_String name, int64_t t) {
    char *message = NULL;
    IronMlTensor *out = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_register_buffer(AS_MODULE(m), STR_ARG(name), AS_TENSOR(t), &out,
                                                     &message));
    return handle_result(st, out, message);
}

Iron_MlStatusResult Iron_mlnative_module_register_module(int64_t m, Iron_String name, int64_t child) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_register_module(AS_MODULE(m), STR_ARG(name), AS_MODULE(child),
                                                     &message));
    return status_result(st, message);
}

Iron_MlNamedHandlesResult Iron_mlnative_module_named_tensors(int64_t m, bool buffers, bool recurse,
                                                              bool every_name) {
    char *message = NULL, *names = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_module_named_tensors(AS_MODULE(m), buffers ? 1 : 0, recurse ? 1 : 0,
                                                   every_name ? 1 : 0, &names, &items, &n, &message));
    Iron_MlNamedHandlesResult r = named_result(st, (void *const *)items, n, names, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

Iron_MlNamedHandlesResult Iron_mlnative_module_named_children(int64_t m, bool recurse) {
    char *message = NULL, *names = NULL;
    IronMlModule **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_module_named_children(AS_MODULE(m), recurse ? 1 : 0, &names, &items, &n,
                                                    &message));
    Iron_MlNamedHandlesResult r = named_result(st, (void *const *)items, n, names, message);
    if (items) iron_ml_modules_free(items);
    return r;
}

Iron_MlStatusResult Iron_mlnative_module_train(int64_t m, bool on) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_train(AS_MODULE(m), on ? 1 : 0, &message));
    return status_result(st, message);
}

bool Iron_mlnative_module_is_training(int64_t m) { return iron_ml_module_is_training(AS_MODULE(m)) != 0; }

Iron_MlStatusResult Iron_mlnative_module_to(int64_t m, bool has_device, int64_t device_type,
                                            int64_t device_index, bool has_dtype, int64_t dtype) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_to(AS_MODULE(m), has_device ? 1 : 0, (int32_t)device_type,
                                        device_index, has_dtype ? 1 : 0, (int32_t)dtype, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_module_zero_grad(int64_t m, bool set_to_none) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_zero_grad(AS_MODULE(m), set_to_none ? 1 : 0, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_module_save(int64_t m, int64_t a) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_save(AS_MODULE(m), AS_OUT_ARC(a), &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_module_load(int64_t m, int64_t a) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_module_load(AS_MODULE(m), AS_IN_ARC(a), &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_layer_new(int64_t kind, Iron_List_int64_t ints, Iron_List_double floats,
                                            Iron_List_int64_t tensors) {
    char *message = NULL;
    IronMlModule *m = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_layer_new((int32_t)kind, ints.items, ints.count, floats.items, floats.count,
                                        (IronMlTensor *const *)tensors.items, tensors.count, &m, &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(m) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlHandlesResult Iron_mlnative_layer_forward(int64_t m, Iron_List_int64_t inputs) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_layer_forward(AS_MODULE(m), (IronMlTensor *const *)inputs.items,
                                            inputs.count, &items, &n, &message));
    Iron_MlHandlesResult r = handles_result(st, items, n, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

/* The same entry under two other names, for what the thread rule reads in
 * their declarations: the layers that update running statistics call the
 * first, those whose output is never their input the second. */
Iron_MlHandlesResult Iron_mlnative_layer_forward_stats(int64_t m, Iron_List_int64_t inputs) {
    return Iron_mlnative_layer_forward(m, inputs);
}

Iron_MlHandlesResult Iron_mlnative_layer_forward_new(int64_t m, Iron_List_int64_t inputs) {
    return Iron_mlnative_layer_forward(m, inputs);
}

Iron_MlHandlesResult Iron_mlnative_layer_call(int64_t m, int64_t method, Iron_List_int64_t inputs,
                                             Iron_List_int64_t ints) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_layer_call(AS_MODULE(m), (int32_t)method,
                                                   (IronMlTensor *const *)inputs.items, inputs.count,
                                                   ints.items, ints.count, &items, &n, &message));
    Iron_MlHandlesResult r = handles_result(st, items, n, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

Iron_MlFloatResult Iron_mlnative_init_calculate_gain(int64_t nonlinearity, double param) {
    char *message = NULL;
    double v = 0;
    IronMlStatus st = ABI_GATED(iron_ml_init_calculate_gain((int32_t)nonlinearity, param, &v, &message));
    return float_result(st, v, message);
}

Iron_MlHandleResult Iron_mlnative_init_apply(int64_t kind, int64_t t, double a, double b, int64_t mode,
                                             int64_t nonlinearity) {
    char *message = NULL;
    IronMlTensor *out = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_init_apply((int32_t)kind, AS_TENSOR(t), a, b, (int32_t)mode,
                                         (int32_t)nonlinearity, &out, &message));
    return handle_result(st, out, message);
}

Iron_MlFloatResult Iron_mlnative_clip_grad_norm(Iron_List_int64_t params, double max_norm,
                                                double norm_type, bool error_if_nonfinite) {
    char *message = NULL;
    double v = 0;
    IronMlStatus st = ABI_GATED(iron_ml_clip_grad_norm((IronMlTensor *const *)params.items, params.count, max_norm,
                                             norm_type, error_if_nonfinite ? 1 : 0, &v, &message));
    return float_result(st, v, message);
}

Iron_MlStatusResult Iron_mlnative_clip_grad_value(Iron_List_int64_t params, double clip_value) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_clip_grad_value((IronMlTensor *const *)params.items, params.count,
                                              clip_value, &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_parameters_to_vector(Iron_List_int64_t params) {
    char *message = NULL;
    IronMlTensor *out = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_parameters_to_vector((IronMlTensor *const *)params.items, params.count,
                                                   &out, &message));
    return handle_result(st, out, message);
}

Iron_MlStatusResult Iron_mlnative_vector_to_parameters(int64_t vec, Iron_List_int64_t params) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_vector_to_parameters(AS_TENSOR(vec), (IronMlTensor *const *)params.items,
                                                   params.count, &message));
    return status_result(st, message);
}

/* ── ml_optim.iron ───────────────────────────────────────────────────── */

#define AS_OPTIM(h) ((IronMlOptimizer *)(intptr_t)(h))
#define AS_SCHED(h) ((IronMlScheduler *)(intptr_t)(h))

/* A new reference to h, for a callback result the bridge takes over. */
int64_t Iron_mlnative_tensor_retain(int64_t h) {
    iron_ml_tensor_retain(AS_TENSOR(h));
    return h;
}

Iron_MlHandleResult Iron_mlnative_optimizer_new(int64_t kind, Iron_List_int64_t params, Iron_List_double nums,
                                                Iron_List_int64_t ints) {
    char *message = NULL;
    IronMlOptimizer *o = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_new((int32_t)kind, (IronMlTensor *const *)params.items, params.count,
                                            nums.items, nums.count, ints.items, ints.count, &o, &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(o) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_optimizer_release(int64_t o) { iron_ml_optimizer_release(AS_OPTIM(o)); }

Iron_MlStatusResult Iron_mlnative_optimizer_add_param_group(int64_t o, Iron_List_int64_t params, bool has_options,
                                                            Iron_List_double nums, Iron_List_int64_t ints) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_add_param_group(AS_OPTIM(o), (IronMlTensor *const *)params.items,
                                                        params.count, has_options ? 1 : 0, nums.items,
                                                        nums.count, ints.items, ints.count, &message));
    return status_result(st, message);
}

int64_t Iron_mlnative_optimizer_group_count(int64_t o) { return iron_ml_optimizer_group_count(AS_OPTIM(o)); }

Iron_MlFloatResult Iron_mlnative_optimizer_group_lr(int64_t o, int64_t group) {
    char *message = NULL;
    double v = 0;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_group_lr(AS_OPTIM(o), group, &v, &message));
    return float_result(st, v, message);
}

Iron_MlStatusResult Iron_mlnative_optimizer_set_group_lr(int64_t o, int64_t group, double lr) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_set_group_lr(AS_OPTIM(o), group, lr, &message));
    return status_result(st, message);
}

Iron_MlHandlesResult Iron_mlnative_optimizer_group_params(int64_t o, int64_t group) {
    char *message = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_group_params(AS_OPTIM(o), group, &items, &n, &message));
    Iron_MlHandlesResult r = handles_result(st, items, n, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

Iron_MlStatusResult Iron_mlnative_optimizer_zero_grad(int64_t o, bool set_to_none) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_zero_grad(AS_OPTIM(o), set_to_none ? 1 : 0, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_optimizer_step(int64_t o) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_step(AS_OPTIM(o), &message));
    return status_result(st, message);
}

/* The loss closure: an Iron `func() -> Int` returning a tensor handle the
 * bridge takes over, or 0 when the closure failed (its error is kept on
 * the Iron side). Called by the bridge on this thread during the step. */
static IronMlTensor *loss_trampoline(void *ctx) {
    Iron_Closure *c = (Iron_Closure *)ctx;
    int64_t (*fn)(void *);
    memcpy(&fn, &c->fn, sizeof fn);
    return AS_TENSOR(fn(c->env));
}

Iron_MlFloatResult Iron_mlnative_optimizer_step_closure(int64_t o, Iron_Closure closure) {
    char *message = NULL;
    double loss = 0;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_step_closure(AS_OPTIM(o), loss_trampoline, &closure, &loss, &message));
    return float_result(st, loss, message);
}

Iron_MlStatusResult Iron_mlnative_optimizer_save(int64_t o, int64_t a) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_save(AS_OPTIM(o), AS_OUT_ARC(a), &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_optimizer_load(int64_t o, int64_t a) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_optimizer_load(AS_OPTIM(o), AS_IN_ARC(a), &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_step_lr_new(int64_t o, int64_t step_size, double gamma) {
    char *message = NULL;
    IronMlScheduler *s = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_step_lr_new(AS_OPTIM(o), step_size, gamma, &s, &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(s) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlHandleResult Iron_mlnative_plateau_new(int64_t o, bool max_mode, double factor, int64_t patience,
                                              double threshold, bool absolute_threshold, int64_t cooldown,
                                              Iron_List_double min_lr, double eps) {
    char *message = NULL;
    IronMlScheduler *s = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_plateau_new(AS_OPTIM(o), max_mode ? 1 : 0, factor, patience, threshold,
                                          absolute_threshold ? 1 : 0, cooldown, min_lr.items, min_lr.count,
                                          eps, &s, &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(s) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_scheduler_release(int64_t s) { iron_ml_scheduler_release(AS_SCHED(s)); }

Iron_MlStatusResult Iron_mlnative_scheduler_step(int64_t s, bool has_metric, double metric) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_scheduler_step(AS_SCHED(s), has_metric ? 1 : 0, metric, &message));
    return status_result(st, message);
}

#define AS_SCALER(h) ((IronMlGradScaler *)(intptr_t)(h))

Iron_MlHandleResult Iron_mlnative_grad_scaler_new(int64_t device_type, int64_t device_index, double init_scale,
                                                  double growth_factor, double backoff_factor,
                                                  int64_t growth_interval, bool enabled) {
    char *message = NULL;
    IronMlGradScaler *s = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_grad_scaler_new((int32_t)device_type, device_index, init_scale, growth_factor,
                                                        backoff_factor, growth_interval, enabled ? 1 : 0, &s,
                                                        &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(s) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_grad_scaler_release(int64_t s) { iron_ml_grad_scaler_release(AS_SCALER(s)); }

Iron_MlHandleResult Iron_mlnative_grad_scaler_scale(int64_t s, int64_t outputs) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_grad_scaler_scale(AS_SCALER(s), AS_TENSOR(outputs), &t, &message));
    return handle_result(st, t, message);
}

Iron_MlStatusResult Iron_mlnative_grad_scaler_unscale(int64_t s, int64_t o) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_grad_scaler_unscale(AS_SCALER(s), AS_OPTIM(o), &message));
    return status_result(st, message);
}

Iron_MlBoolResult Iron_mlnative_grad_scaler_step(int64_t s, int64_t o) {
    char *message = NULL;
    int32_t stepped = 0;
    IronMlStatus st = ABI_GATED(iron_ml_grad_scaler_step(AS_SCALER(s), AS_OPTIM(o), &stepped, &message));
    return bool_result(st, stepped, message);
}

Iron_MlStatusResult Iron_mlnative_grad_scaler_update(int64_t s, bool has_new_scale, double new_scale) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_grad_scaler_update(AS_SCALER(s), has_new_scale ? 1 : 0, new_scale, &message));
    return status_result(st, message);
}

/* (unused, Int field, Float field, code, message). */
Iron_MlScalarResult Iron_mlnative_grad_scaler_get(int64_t s, int64_t field) {
    char *message = NULL;
    IronMlScalar v = {0, 0, 0.0};
    IronMlStatus st = ABI_GATED(iron_ml_grad_scaler_get(AS_SCALER(s), (int32_t)field, &v.f, &v.i, &message));
    return scalar_result(st, v, message);
}

void Iron_mlnative_grad_scaler_set(int64_t s, int64_t field, double f, int64_t i) {
    iron_ml_grad_scaler_set(AS_SCALER(s), (int32_t)field, f, i);
}

Iron_MlStatusResult Iron_mlnative_grad_scaler_load_state(int64_t s, double scale, double growth_factor,
                                                         double backoff_factor, int64_t growth_interval,
                                                         int64_t growth_tracker) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_grad_scaler_load_state(AS_SCALER(s), scale, growth_factor, backoff_factor,
                                                               growth_interval, growth_tracker, &message));
    return status_result(st, message);
}

/* ── ml_jit.iron ─────────────────────────────────────────────────────── */

#define AS_IVALUE(h) ((IronMlIValue *)(intptr_t)(h))
#define AS_SCRIPT(h) ((IronMlScriptModule *)(intptr_t)(h))

static Iron_MlHandleResult object_result(IronMlStatus st, void *h, char *message) {
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? (int64_t)(intptr_t)h : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

/* An Iron list of value handles as an array of pointers (the caller
 * frees it); NULL for an empty list or when out of memory (*ok false). */
static IronMlIValue **ivalue_array(Iron_List_int64_t items, bool *ok) {
    *ok = true;
    if (items.count <= 0) return NULL;
    IronMlIValue **arr = (IronMlIValue **)malloc(sizeof(IronMlIValue *) * (size_t)items.count);
    if (!arr) {
        *ok = false;
        return NULL;
    }
    for (int64_t k = 0; k < items.count; k++) arr[k] = AS_IVALUE(items.items[k]);
    return arr;
}

static Iron_MlHandleResult out_of_memory_result(void) {
    Iron_MlHandleResult r;
    r.v0 = 0;
    r.v1 = IRON_ML_ERR_OUT_OF_MEMORY;
    r.v2 = str_c("out of memory");
    return r;
}

/* n value handles from the bridge's array (freed here) into an Iron list. */
static Iron_List_int64_t ivalue_list(IronMlIValue **items, int64_t n) {
    Iron_List_int64_t l = Iron_List_int64_t_create_with_capacity(n > 0 ? n : 1);
    for (int64_t k = 0; items && k < n; k++) l.items[k] = HANDLE(items[k]);
    l.count = items ? n : 0;
    if (items) iron_ml_ivalues_free(items);
    return l;
}

Iron_MlHandleResult Iron_mlnative_ivalue_new(int64_t kind, int64_t i, double f, Iron_String s, int64_t t) {
    char *message = NULL;
    IronMlIValue *v = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_ivalue_new((int32_t)kind, i, f, STR_ARG(s), AS_TENSOR(t), &v, &message));
    return object_result(st, v, message);
}

Iron_MlHandleResult Iron_mlnative_ivalue_new_sequence(int64_t kind, Iron_List_int64_t items) {
    char *message = NULL;
    IronMlIValue *v = NULL;
    bool ok;
    IronMlIValue **arr = ivalue_array(items, &ok);
    if (!ok) return out_of_memory_result();
    IronMlStatus st = ABI_GATED(iron_ml_ivalue_new_sequence((int32_t)kind, arr, items.count, &v, &message));
    free(arr);
    return object_result(st, v, message);
}

Iron_MlHandleResult Iron_mlnative_ivalue_new_dict(Iron_List_int64_t keys, Iron_List_int64_t values) {
    char *message = NULL;
    IronMlIValue *v = NULL;
    if (keys.count != values.count) {
        Iron_MlHandleResult r;
        r.v0 = 0;
        r.v1 = IRON_ML_ERR_ARGUMENT;
        r.v2 = str_c("as many keys as values are given");
        return r;
    }
    bool ok_k, ok_v;
    IronMlIValue **ks = ivalue_array(keys, &ok_k);
    IronMlIValue **vs = ivalue_array(values, &ok_v);
    if (!ok_k || !ok_v) {
        free(ks);
        free(vs);
        return out_of_memory_result();
    }
    IronMlStatus st = ABI_GATED(iron_ml_ivalue_new_dict(ks, vs, keys.count, &v, &message));
    free(ks);
    free(vs);
    return object_result(st, v, message);
}

void Iron_mlnative_ivalue_release(int64_t v) { iron_ml_ivalue_release(AS_IVALUE(v)); }

int64_t Iron_mlnative_ivalue_kind(int64_t v) { return iron_ml_ivalue_kind(AS_IVALUE(v)); }

Iron_String Iron_mlnative_ivalue_describe(int64_t v, int64_t what) {
    char *s = iron_ml_ivalue_describe(AS_IVALUE(v), (int32_t)what);
    Iron_String r = str_c(s);
    if (s) iron_ml_string_free(s);
    return r;
}

Iron_MlValueResult Iron_mlnative_ivalue_scalar(int64_t v, int64_t want) {
    char *message = NULL;
    int64_t i = 0;
    double f = 0.0;
    char *s = NULL;
    int64_t s_len = 0;
    IronMlStatus st = ABI_GATED(iron_ml_ivalue_scalar(AS_IVALUE(v), (int32_t)want, &i, &f, &s, &s_len, &message));
    Iron_MlValueResult r;
    r.v0 = i;
    r.v1 = f;
    r.v2 = take_bytes(s, s_len);
    r.v3 = st;
    r.v4 = take_message(message);
    return r;
}

Iron_MlHandleResult Iron_mlnative_ivalue_tensor(int64_t v) {
    char *message = NULL;
    IronMlTensor *t = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_ivalue_tensor(AS_IVALUE(v), &t, &message));
    return handle_result(st, t, message);
}

Iron_MlHandlesResult Iron_mlnative_ivalue_elements(int64_t v) {
    char *message = NULL;
    IronMlIValue **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_ivalue_elements(AS_IVALUE(v), &items, &n, &message));
    Iron_MlHandlesResult r;
    r.v0 = ivalue_list(st == IRON_ML_OK ? items : NULL, n);
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlDictItemsResult Iron_mlnative_ivalue_dict_items(int64_t v) {
    char *message = NULL;
    IronMlIValue **keys = NULL, **values = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_ivalue_dict_items(AS_IVALUE(v), &keys, &values, &n, &message));
    Iron_MlDictItemsResult r;
    r.v0 = ivalue_list(st == IRON_ML_OK ? keys : NULL, n);
    r.v1 = ivalue_list(st == IRON_ML_OK ? values : NULL, n);
    r.v2 = st;
    r.v3 = take_message(message);
    return r;
}

Iron_MlHandleResult Iron_mlnative_script_load(Iron_String path, int64_t device_type, int64_t device_index) {
    char *message = NULL;
    IronMlScriptModule *m = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_script_load(STR_ARG(path), (int32_t)device_type, device_index, &m, &message));
    return object_result(st, m, message);
}

void Iron_mlnative_script_release(int64_t m) { iron_ml_script_release(AS_SCRIPT(m)); }

Iron_MlHandleResult Iron_mlnative_script_run_method(int64_t m, Iron_String name, Iron_List_int64_t inputs) {
    char *message = NULL;
    IronMlIValue *v = NULL;
    bool ok;
    IronMlIValue **arr = ivalue_array(inputs, &ok);
    if (!ok) return out_of_memory_result();
    IronMlStatus st = ABI_GATED(iron_ml_script_run_method(AS_SCRIPT(m), STR_ARG(name), arr, inputs.count, &v,
                                                          &message));
    free(arr);
    return object_result(st, v, message);
}

Iron_MlStringResult Iron_mlnative_script_method_names(int64_t m) {
    char *message = NULL;
    char *names = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_script_method_names(AS_SCRIPT(m), &names, &message));
    Iron_MlStringResult r;
    r.v0 = take_message(names);
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlHandleResult Iron_mlnative_script_attr(int64_t m, Iron_String name, bool try_) {
    char *message = NULL;
    IronMlIValue *v = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_script_attr(AS_SCRIPT(m), STR_ARG(name), try_ ? 1 : 0, &v, &message));
    return object_result(st, v, message);
}

Iron_MlStatusResult Iron_mlnative_script_setattr(int64_t m, Iron_String name, int64_t v) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_script_setattr(AS_SCRIPT(m), STR_ARG(name), AS_IVALUE(v), &message));
    return status_result(st, message);
}

Iron_MlNamedHandlesResult Iron_mlnative_script_named_tensors(int64_t m, bool buffers, bool recurse) {
    char *message = NULL, *names = NULL;
    IronMlTensor **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_script_named_tensors(AS_SCRIPT(m), buffers ? 1 : 0, recurse ? 1 : 0, &names,
                                                             &items, &n, &message));
    Iron_MlNamedHandlesResult r = named_result(st, (void *const *)items, n, names, message);
    if (items) iron_ml_handles_free(items);
    return r;
}

Iron_MlNamedHandlesResult Iron_mlnative_script_named_children(int64_t m, bool recurse) {
    char *message = NULL, *names = NULL;
    IronMlScriptModule **items = NULL;
    int64_t n = 0;
    IronMlStatus st = ABI_GATED(iron_ml_script_named_children(AS_SCRIPT(m), recurse ? 1 : 0, &names, &items, &n,
                                                              &message));
    Iron_MlNamedHandlesResult r = named_result(st, (void *const *)items, n, names, message);
    if (items) iron_ml_script_modules_free(items);
    return r;
}

Iron_MlStatusResult Iron_mlnative_script_train(int64_t m, bool on) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_script_train(AS_SCRIPT(m), on ? 1 : 0, &message));
    return status_result(st, message);
}

bool Iron_mlnative_script_is_training(int64_t m) { return iron_ml_script_is_training(AS_SCRIPT(m)) != 0; }

Iron_MlStatusResult Iron_mlnative_script_to(int64_t m, bool has_device, int64_t device_type, int64_t device_index,
                                            bool has_dtype, int64_t dtype) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_script_to(AS_SCRIPT(m), has_device ? 1 : 0, (int32_t)device_type,
                                                  device_index, has_dtype ? 1 : 0, (int32_t)dtype, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_script_save(int64_t m, Iron_String path) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_script_save(AS_SCRIPT(m), STR_ARG(path), &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_pickle_load(Iron_String path, int64_t device_type, int64_t device_index) {
    char *message = NULL;
    IronMlIValue *v = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_pickle_load(STR_ARG(path), (int32_t)device_type, device_index, &v, &message));
    return object_result(st, v, message);
}

Iron_MlStatusResult Iron_mlnative_pickle_save(int64_t v, Iron_String path) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_pickle_save(AS_IVALUE(v), STR_ARG(path), &message));
    return status_result(st, message);
}

Iron_MlHandleResult Iron_mlnative_script_transform(int64_t m, int64_t what) {
    char *message = NULL;
    IronMlScriptModule *out = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_script_transform(AS_SCRIPT(m), (int32_t)what, &out, &message));
    return object_result(st, out, message);
}

Iron_String Iron_mlnative_script_type_name(int64_t m) {
    char *s = iron_ml_script_type_name(AS_SCRIPT(m));
    Iron_String r = str_c(s);
    if (s) iron_ml_string_free(s);
    return r;
}

bool Iron_mlnative_graph_executor_optimize(void) { return iron_ml_graph_executor_optimize() != 0; }

void Iron_mlnative_set_graph_executor_optimize(bool on) { iron_ml_set_graph_executor_optimize(on ? 1 : 0); }

#include "iron_ml_ops_glue.h"

/* ── ml_data.iron ────────────────────────────────────────────────────── */

#define AS_SAMPLER(h) ((IronMlSampler *)(intptr_t)(h))

Iron_MlHandleResult Iron_mlnative_sampler_new(int64_t kind, int64_t size, int64_t replicas, int64_t rank,
                                              bool allow_duplicates) {
    char *message = NULL;
    IronMlSampler *s = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_sampler_new((int32_t)kind, size, replicas, rank, allow_duplicates ? 1 : 0, &s,
                                          &message));
    Iron_MlHandleResult r;
    r.v0 = st == IRON_ML_OK ? HANDLE(s) : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

void Iron_mlnative_sampler_release(int64_t s) { iron_ml_sampler_release(AS_SAMPLER(s)); }

Iron_MlStatusResult Iron_mlnative_sampler_reset(int64_t s, bool has_size, int64_t size) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_sampler_reset(AS_SAMPLER(s), has_size ? 1 : 0, size, &message));
    return status_result(st, message);
}

/* The next batch of indices; an empty list at the end of the epoch. */
Iron_MlIntsResult Iron_mlnative_sampler_next(int64_t s, int64_t batch_size) {
    char *message = NULL;
    Iron_MlIntsResult r;
    int64_t cap = batch_size > 0 ? batch_size : 1;
    r.v0 = Iron_List_int64_t_create_with_capacity(cap);
    int64_t count = 0;
    IronMlStatus st = ABI_GATED(iron_ml_sampler_next(AS_SAMPLER(s), batch_size, r.v0.items, cap, &count, &message));
    r.v0.count = st == IRON_ML_OK ? count : 0;
    r.v1 = st;
    r.v2 = take_message(message);
    return r;
}

Iron_MlStatusResult Iron_mlnative_sampler_set_epoch(int64_t s, int64_t epoch) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_sampler_set_epoch(AS_SAMPLER(s), epoch, &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_sampler_save(int64_t s, int64_t a) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_sampler_save(AS_SAMPLER(s), AS_OUT_ARC(a), &message));
    return status_result(st, message);
}

Iron_MlStatusResult Iron_mlnative_sampler_load(int64_t s, int64_t a) {
    char *message = NULL;
    IronMlStatus st = ABI_GATED(iron_ml_sampler_load(AS_SAMPLER(s), AS_IN_ARC(a), &message));
    return status_result(st, message);
}

/* [images, targets] of upstream's MNIST reader. */
Iron_MlHandlesResult Iron_mlnative_mnist_load(Iron_String root, bool train) {
    char *message = NULL;
    IronMlTensor *pair[2] = { NULL, NULL };
    IronMlStatus st = ABI_GATED(iron_ml_mnist_load(STR_ARG(root), train ? 1 : 0, &pair[0], &pair[1], &message));
    return handles_result(st, pair, 2, message);
}
