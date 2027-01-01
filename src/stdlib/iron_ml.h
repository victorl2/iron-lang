#ifndef IRON_ML_H
#define IRON_ML_H

/* iron_ml.h -- the native entry points behind stdlib/ml.iron.
 *
 * Each Iron_mlnative_* function implements a bodyless `MlNative.*`
 * declaration of ml.iron (hand-written ones in iron_ml.c, generated ones
 * in iron_ml_ops_glue.h) and calls the bridge through iron_ml_abi.h. The
 * structs mirror the Iron tuples those declarations return (Int ->
 * int64_t, Float -> double, Bool -> bool, String -> Iron_String, [Float]
 * -> Iron_List_double, [Float32] -> Iron_List_float, [Int] ->
 * Iron_List_int64_t, [Bool] -> Iron_List_bool). Generated C declares the
 * same types itself; the two only agree on layout.
 *
 * A handle is a bridge IronMlTensor (or IronMlGenerator) pointer carried
 * through Iron as Int. A status is 0 on success or an IRON_ML_ERR_* code,
 * with the message of the failure; on success the message is empty. Lists
 * and strings passed in are borrowed; results are owned by the caller. */

#include <stdbool.h>
#include <stdint.h>

#include "runtime/iron_runtime.h"

typedef struct { int64_t v0; int64_t v1; Iron_String v2; } Iron_MlHandleResult;
typedef struct { Iron_List_int64_t v0; int64_t v1; Iron_String v2; } Iron_MlHandlesResult;
typedef struct { double v0; int64_t v1; Iron_String v2; } Iron_MlFloatResult;
typedef struct { Iron_List_double v0; int64_t v1; Iron_String v2; } Iron_MlFloatsResult;
typedef struct { Iron_List_float v0; int64_t v1; Iron_String v2; } Iron_MlFloat32sResult;
typedef struct { Iron_List_int64_t v0; int64_t v1; Iron_String v2; } Iron_MlIntsResult;
typedef struct { Iron_List_bool v0; int64_t v1; Iron_String v2; } Iron_MlBoolsResult;
typedef struct { int64_t v0; Iron_String v1; } Iron_MlStatusResult;
typedef struct { bool v0; int64_t v1; Iron_String v2; } Iron_MlBoolResult;
typedef struct { Iron_String v0; int64_t v1; Iron_String v2; } Iron_MlStringResult;
typedef struct { int64_t v0; int64_t v1; double v2; int64_t v3; Iron_String v4; } Iron_MlScalarResult;
typedef struct { int64_t v0; int64_t v1; bool v2; int64_t v3; Iron_String v4; } Iron_MlViewResult;
/* ([Int] handles, [Int] sizes, [Float] floats, [Int] ints, Int code, String message):
 * a tuple result mixing tensors, tensor lists and numbers (ml_ops.py). */
typedef struct {
    Iron_List_int64_t v0; Iron_List_int64_t v1; Iron_List_double v2; Iron_List_int64_t v3;
    int64_t v4; Iron_String v5;
} Iron_MlMixedResult;

typedef struct { bool v0; Iron_String v1; } Iron_MlNameResult;
/* (Int, Float, String, Int code, String message): an archive value. */
typedef struct { int64_t v0; double v1; Iron_String v2; int64_t v3; Iron_String v4; } Iron_MlValueResult;
/* ([Int] handles, String names, Int code, String message): named module
 * members, the names '\n'-joined. */
typedef struct { Iron_List_int64_t v0; Iron_String v1; int64_t v2; Iron_String v3; } Iron_MlNamedHandlesResult;
/* ([Int] keys, [Int] values, Int code, String message): a dict's entries. */
typedef struct { Iron_List_int64_t v0; Iron_List_int64_t v1; int64_t v2; Iron_String v3; } Iron_MlDictItemsResult;

void                  Iron_mlnative_tensor_release(int64_t h);
Iron_MlHandleResult   Iron_mlnative_from_floats(Iron_List_double values, Iron_List_int64_t sizes,
                                                int64_t device_type, int64_t device_index);
Iron_MlHandleResult   Iron_mlnative_from_float32s(Iron_List_float values, Iron_List_int64_t sizes,
                                                  int64_t device_type, int64_t device_index);
Iron_MlHandleResult   Iron_mlnative_from_ints(Iron_List_int64_t values, Iron_List_int64_t sizes,
                                              int64_t device_type, int64_t device_index);
Iron_MlHandleResult   Iron_mlnative_from_bools(Iron_List_bool values, Iron_List_int64_t sizes,
                                               int64_t device_type, int64_t device_index);
Iron_MlHandleResult   Iron_mlnative_generator_new(int64_t device_type, int64_t device_index,
                                                  int64_t seed);
void                  Iron_mlnative_generator_release(int64_t g);
int64_t               Iron_mlnative_generator_seed(int64_t g);
bool                  Iron_mlnative_defined(int64_t h);
int64_t               Iron_mlnative_dim(int64_t h);
int64_t               Iron_mlnative_numel(int64_t h);
Iron_List_int64_t     Iron_mlnative_sizes(int64_t h);
Iron_List_int64_t     Iron_mlnative_strides(int64_t h);
int64_t               Iron_mlnative_storage_offset(int64_t h);
bool                  Iron_mlnative_is_contiguous(int64_t h);
bool                  Iron_mlnative_is_alias_of(int64_t a, int64_t b);
int64_t               Iron_mlnative_device_index(int64_t h);
Iron_String           Iron_mlnative_dtype_name(int64_t h);
Iron_MlFloatsResult   Iron_mlnative_to_floats(int64_t h);
Iron_MlFloat32sResult Iron_mlnative_to_float32s(int64_t h);
Iron_MlIntsResult     Iron_mlnative_to_ints(int64_t h);
Iron_MlBoolsResult    Iron_mlnative_to_bools(int64_t h);
Iron_MlViewResult     Iron_mlnative_host_view(int64_t h, int64_t host_type);
double                Iron_mlnative_view_float(int64_t data, int64_t i);
float                 Iron_mlnative_view_float32(int64_t data, int64_t i);
int64_t               Iron_mlnative_view_int(int64_t data, int64_t i);
bool                  Iron_mlnative_view_bool(int64_t data, int64_t i);
bool                  Iron_mlnative_requires_grad(int64_t h);
Iron_MlStatusResult   Iron_mlnative_backward(int64_t h);
Iron_MlHandleResult   Iron_mlnative_grad(int64_t h);
Iron_MlHandleResult   Iron_mlnative_to_device(int64_t a, int64_t device_type, int64_t device_index);
int64_t               Iron_mlnative_device_type(int64_t h);
int64_t               Iron_mlnative_dtype(int64_t h);
bool                  Iron_mlnative_cuda_is_available(void);
int64_t               Iron_mlnative_cuda_device_count(void);
Iron_MlStringResult   Iron_mlnative_cuda_device_name(int64_t index);
Iron_MlStatusResult   Iron_mlnative_synchronize(int64_t device_type, int64_t device_index);
Iron_MlHandleResult   Iron_mlnative_cuda_memory_stat(int64_t device_type, int64_t device_index,
                                                     int64_t stat);
Iron_MlStatusResult   Iron_mlnative_cuda_reset_peak_memory_stats(int64_t device_type,
                                                                 int64_t device_index);
Iron_MlStatusResult   Iron_mlnative_cuda_empty_cache(void);
Iron_MlStatusResult   Iron_mlnative_manual_seed(int64_t seed);
Iron_String           Iron_mlnative_backend_kind(void);
Iron_String           Iron_mlnative_backend_version(void);
int64_t               Iron_mlnative_abi_version(void);
int64_t               Iron_mlnative_live_tensors(void);
bool                  Iron_mlnative_cuda_work_started(void);
bool                  Iron_mlnative_cudnn_is_available(void);
int64_t               Iron_mlnative_cudnn_version(void);
Iron_MlStatusResult   Iron_mlnative_set_deterministic_algorithms(bool on, bool warn_only);
bool                  Iron_mlnative_deterministic_algorithms(void);
bool                  Iron_mlnative_deterministic_algorithms_warn_only(void);
Iron_MlStatusResult   Iron_mlnative_flag_set(int64_t flag, bool on);
int64_t               Iron_mlnative_flag(int64_t flag);
Iron_MlStatusResult   Iron_mlnative_set_float32_matmul_precision(int64_t precision);
int64_t               Iron_mlnative_float32_matmul_precision(void);
Iron_MlStatusResult   Iron_mlnative_set_num_threads(int64_t n);
int64_t               Iron_mlnative_num_threads(void);
Iron_MlStatusResult   Iron_mlnative_set_num_interop_threads(int64_t n);
int64_t               Iron_mlnative_num_interop_threads(void);
Iron_MlStatusResult   Iron_mlnative_set_cublas_workspace_config(Iron_String config);
Iron_String           Iron_mlnative_cublas_workspace_config(void);

/* ml_autograd.iron */
Iron_MlStatusResult   Iron_mlnative_backward_with(int64_t h, int64_t gradient, int64_t retain_graph,
                                                  bool create_graph, Iron_List_int64_t inputs);
Iron_MlStatusResult   Iron_mlnative_set_grad(int64_t h, int64_t g);
Iron_MlNameResult     Iron_mlnative_grad_fn_name(int64_t h);
Iron_MlHandlesResult  Iron_mlnative_autograd_grad(Iron_List_int64_t outputs, Iron_List_int64_t inputs,
                                                  Iron_List_int64_t grad_outputs, int64_t retain_graph,
                                                  bool create_graph, bool allow_unused);
bool                  Iron_mlnative_grad_mode_enabled(void);
void                  Iron_mlnative_grad_mode_set(bool on);
bool                  Iron_mlnative_inference_mode_enabled(void);
bool                  Iron_mlnative_anomaly_mode_enabled(void);
void                  Iron_mlnative_anomaly_mode_set(bool on, bool check_nan);
int64_t               Iron_mlnative_guard_new(int64_t kind, bool on);
void                  Iron_mlnative_guard_release(int64_t g);
Iron_MlHandleResult   Iron_mlnative_autocast_guard_new(int64_t device_type, bool has_dtype, int64_t dtype,
                                                       bool enabled, bool has_cache, bool cache_enabled);
bool                  Iron_mlnative_autocast_enabled(int64_t device_type);
int64_t               Iron_mlnative_autocast_dtype(int64_t device_type);
bool                  Iron_mlnative_autocast_cache_enabled(void);
void Iron_mlnative_callback_fail(int64_t code, Iron_String message);
Iron_MlHandleResult Iron_mlnative_register_hook(int64_t t, Iron_Closure hook);
Iron_MlStatusResult Iron_mlnative_remove_hook(int64_t t, int64_t id);
Iron_MlHandlesResult Iron_mlnative_function_apply(Iron_Closure forward, Iron_Closure backward,
                                                  Iron_List_int64_t inputs);
Iron_MlHandleResult Iron_mlnative_grad_fn(int64_t t);
void Iron_mlnative_node_release(int64_t n);
Iron_String Iron_mlnative_node_name(int64_t n);
Iron_MlHandlesResult Iron_mlnative_node_next_functions(int64_t n);
Iron_MlHandleResult Iron_mlnative_node_register_hook(int64_t n, bool post, Iron_Closure hook);
Iron_MlStatusResult Iron_mlnative_node_remove_hook(int64_t n, bool post, int64_t id);
Iron_MlHandleResult Iron_mlnative_register_post_accumulate_grad_hook(int64_t t, Iron_Closure hook);
Iron_MlStatusResult Iron_mlnative_remove_post_accumulate_grad_hook(int64_t t, int64_t id);
Iron_MlStatusResult Iron_mlnative_queue_callback(Iron_Closure callback);
Iron_MlHandlesResult Iron_mlnative_call_outputs(int64_t c);
Iron_MlHandlesResult Iron_mlnative_call_inputs(int64_t c);
Iron_MlStatusResult Iron_mlnative_call_set_results(int64_t c, Iron_List_int64_t items);
Iron_MlStatusResult Iron_mlnative_call_save_for_backward(int64_t c, Iron_List_int64_t items);
Iron_MlHandlesResult Iron_mlnative_call_saved(int64_t c);
Iron_MlStatusResult Iron_mlnative_call_mark_dirty(int64_t c, Iron_List_int64_t items);
Iron_MlStatusResult Iron_mlnative_call_mark_non_differentiable(int64_t c, Iron_List_int64_t items);
Iron_MlStatusResult Iron_mlnative_call_set_materialize_grads(int64_t c, bool on);
Iron_MlBoolResult Iron_mlnative_call_needs_input_grad(int64_t c, int64_t i);
Iron_MlStatusResult Iron_mlnative_call_set_data(int64_t c, Iron_String key, int64_t kind, int64_t i, double f,
                                                Iron_String s);
Iron_MlValueResult Iron_mlnative_call_data(int64_t c, Iron_String key, int64_t want);

/* ml_serialize.iron */
Iron_MlHandleResult   Iron_mlnative_output_archive_new(void);
void                  Iron_mlnative_output_archive_release(int64_t a);
Iron_MlStatusResult   Iron_mlnative_output_archive_write_tensor(int64_t a, Iron_String key, int64_t t,
                                                                bool is_buffer);
Iron_MlStatusResult   Iron_mlnative_output_archive_write_archive(int64_t a, Iron_String key,
                                                                 int64_t child);
Iron_MlStatusResult   Iron_mlnative_output_archive_write_value(int64_t a, Iron_String key, int64_t kind,
                                                               int64_t i, double f, Iron_String s);
Iron_MlStatusResult   Iron_mlnative_output_archive_save_to(int64_t a, Iron_String path);
Iron_MlHandleResult   Iron_mlnative_input_archive_load(Iron_String path, int64_t device_type,
                                                       int64_t device_index);
void                  Iron_mlnative_input_archive_release(int64_t a);
Iron_MlStringResult   Iron_mlnative_input_archive_keys(int64_t a);
Iron_MlHandleResult   Iron_mlnative_input_archive_read_tensor(int64_t a, Iron_String key,
                                                              bool is_buffer, bool try_);
Iron_MlHandleResult   Iron_mlnative_input_archive_read_archive(int64_t a, Iron_String key);
Iron_MlValueResult    Iron_mlnative_input_archive_read_value(int64_t a, Iron_String key, int64_t kind);
Iron_MlStatusResult   Iron_mlnative_save_tensors(Iron_List_int64_t handles, Iron_String path);
Iron_MlHandlesResult  Iron_mlnative_load_tensors(Iron_String path);

/* ml_nn.iron */
Iron_MlHandleResult Iron_mlnative_module_new(Iron_String name);
void Iron_mlnative_module_release(int64_t m);
Iron_String Iron_mlnative_module_name(int64_t m);
Iron_String Iron_mlnative_module_describe(int64_t m);
Iron_MlHandleResult Iron_mlnative_module_register_parameter(int64_t m, Iron_String name, int64_t t, bool requires_grad);
Iron_MlHandleResult Iron_mlnative_module_register_buffer(int64_t m, Iron_String name, int64_t t);
Iron_MlStatusResult Iron_mlnative_module_register_module(int64_t m, Iron_String name, int64_t child);
Iron_MlNamedHandlesResult Iron_mlnative_module_named_tensors(int64_t m, bool buffers, bool recurse,
                                                              bool every_name);
Iron_MlNamedHandlesResult Iron_mlnative_module_named_children(int64_t m, bool recurse);
Iron_MlStatusResult Iron_mlnative_module_train(int64_t m, bool on);
bool Iron_mlnative_module_is_training(int64_t m);
Iron_MlStatusResult Iron_mlnative_module_to(int64_t m, bool has_device, int64_t device_type, int64_t device_index, bool has_dtype, int64_t dtype);
Iron_MlStatusResult Iron_mlnative_module_zero_grad(int64_t m, bool set_to_none);
Iron_MlStatusResult Iron_mlnative_module_save(int64_t m, int64_t a);
Iron_MlStatusResult Iron_mlnative_module_load(int64_t m, int64_t a);
Iron_MlHandleResult Iron_mlnative_layer_new(int64_t kind, Iron_List_int64_t ints, Iron_List_double floats,
                                            Iron_List_int64_t tensors);
Iron_MlHandlesResult Iron_mlnative_layer_forward(int64_t m, Iron_List_int64_t inputs);
Iron_MlHandlesResult Iron_mlnative_layer_forward_stats(int64_t m, Iron_List_int64_t inputs);
Iron_MlHandlesResult Iron_mlnative_layer_forward_new(int64_t m, Iron_List_int64_t inputs);
Iron_MlHandlesResult Iron_mlnative_layer_call(int64_t m, int64_t method, Iron_List_int64_t inputs,
                                             Iron_List_int64_t ints);
Iron_MlFloatResult Iron_mlnative_init_calculate_gain(int64_t nonlinearity, double param);
Iron_MlHandleResult Iron_mlnative_init_apply(int64_t kind, int64_t t, double a, double b, int64_t mode, int64_t nonlinearity);
Iron_MlFloatResult Iron_mlnative_clip_grad_norm(Iron_List_int64_t params, double max_norm, double norm_type, bool error_if_nonfinite);
Iron_MlStatusResult Iron_mlnative_clip_grad_value(Iron_List_int64_t params, double clip_value);
Iron_MlHandleResult Iron_mlnative_parameters_to_vector(Iron_List_int64_t params);
Iron_MlStatusResult Iron_mlnative_vector_to_parameters(int64_t vec, Iron_List_int64_t params);

/* ml_optim.iron */
int64_t Iron_mlnative_tensor_retain(int64_t h);
Iron_MlHandleResult Iron_mlnative_optimizer_new(int64_t kind, Iron_List_int64_t params, Iron_List_double nums, Iron_List_int64_t ints);
void Iron_mlnative_optimizer_release(int64_t o);
Iron_MlStatusResult Iron_mlnative_optimizer_add_param_group(int64_t o, Iron_List_int64_t params, bool has_options, Iron_List_double nums, Iron_List_int64_t ints);
int64_t Iron_mlnative_optimizer_group_count(int64_t o);
Iron_MlFloatResult Iron_mlnative_optimizer_group_lr(int64_t o, int64_t group);
Iron_MlStatusResult Iron_mlnative_optimizer_set_group_lr(int64_t o, int64_t group, double lr);
Iron_MlHandlesResult Iron_mlnative_optimizer_group_params(int64_t o, int64_t group);
Iron_MlStatusResult Iron_mlnative_optimizer_zero_grad(int64_t o, bool set_to_none);
Iron_MlStatusResult Iron_mlnative_optimizer_step(int64_t o);
Iron_MlFloatResult Iron_mlnative_optimizer_step_closure(int64_t o, Iron_Closure closure);
Iron_MlStatusResult Iron_mlnative_optimizer_save(int64_t o, int64_t a);
Iron_MlStatusResult Iron_mlnative_optimizer_load(int64_t o, int64_t a);
Iron_MlHandleResult Iron_mlnative_step_lr_new(int64_t o, int64_t step_size, double gamma);
Iron_MlHandleResult Iron_mlnative_plateau_new(int64_t o, bool max_mode, double factor, int64_t patience, double threshold, bool absolute_threshold, int64_t cooldown, Iron_List_double min_lr, double eps);
void Iron_mlnative_scheduler_release(int64_t s);
Iron_MlStatusResult Iron_mlnative_scheduler_step(int64_t s, bool has_metric, double metric);
Iron_MlHandleResult Iron_mlnative_grad_scaler_new(int64_t device_type, int64_t device_index, double init_scale,
                                                  double growth_factor, double backoff_factor,
                                                  int64_t growth_interval, bool enabled);
void Iron_mlnative_grad_scaler_release(int64_t s);
Iron_MlHandleResult Iron_mlnative_grad_scaler_scale(int64_t s, int64_t outputs);
Iron_MlStatusResult Iron_mlnative_grad_scaler_unscale(int64_t s, int64_t o);
Iron_MlBoolResult Iron_mlnative_grad_scaler_step(int64_t s, int64_t o);
Iron_MlStatusResult Iron_mlnative_grad_scaler_update(int64_t s, bool has_new_scale, double new_scale);
Iron_MlScalarResult Iron_mlnative_grad_scaler_get(int64_t s, int64_t field);
void Iron_mlnative_grad_scaler_set(int64_t s, int64_t field, double f, int64_t i);
Iron_MlStatusResult Iron_mlnative_grad_scaler_load_state(int64_t s, double scale, double growth_factor,
                                                         double backoff_factor, int64_t growth_interval,
                                                         int64_t growth_tracker);

/* ml_data.iron */
Iron_MlHandleResult Iron_mlnative_sampler_new(int64_t kind, int64_t size, int64_t replicas, int64_t rank, bool allow_duplicates);
void Iron_mlnative_sampler_release(int64_t s);
Iron_MlStatusResult Iron_mlnative_sampler_reset(int64_t s, bool has_size, int64_t size);
Iron_MlIntsResult Iron_mlnative_sampler_next(int64_t s, int64_t batch_size);
Iron_MlStatusResult Iron_mlnative_sampler_set_epoch(int64_t s, int64_t epoch);
Iron_MlStatusResult Iron_mlnative_sampler_save(int64_t s, int64_t a);
Iron_MlStatusResult Iron_mlnative_sampler_load(int64_t s, int64_t a);
Iron_MlHandlesResult Iron_mlnative_mnist_load(Iron_String root, bool train);

/* ml_jit.iron */
Iron_MlHandleResult Iron_mlnative_ivalue_new(int64_t kind, int64_t i, double f, Iron_String s, int64_t t);
Iron_MlHandleResult Iron_mlnative_ivalue_new_sequence(int64_t kind, Iron_List_int64_t items);
Iron_MlHandleResult Iron_mlnative_ivalue_new_dict(Iron_List_int64_t keys, Iron_List_int64_t values);
void Iron_mlnative_ivalue_release(int64_t v);
int64_t Iron_mlnative_ivalue_kind(int64_t v);
Iron_String Iron_mlnative_ivalue_describe(int64_t v, int64_t what);
Iron_MlValueResult Iron_mlnative_ivalue_scalar(int64_t v, int64_t want);
Iron_MlHandleResult Iron_mlnative_ivalue_tensor(int64_t v);
Iron_MlHandlesResult Iron_mlnative_ivalue_elements(int64_t v);
Iron_MlDictItemsResult Iron_mlnative_ivalue_dict_items(int64_t v);
Iron_MlHandleResult Iron_mlnative_script_load(Iron_String path, int64_t device_type, int64_t device_index);
void Iron_mlnative_script_release(int64_t m);
Iron_MlHandleResult Iron_mlnative_script_run_method(int64_t m, Iron_String name, Iron_List_int64_t inputs);
Iron_MlStringResult Iron_mlnative_script_method_names(int64_t m);
Iron_MlHandleResult Iron_mlnative_script_attr(int64_t m, Iron_String name, bool try_);
Iron_MlStatusResult Iron_mlnative_script_setattr(int64_t m, Iron_String name, int64_t v);
Iron_MlNamedHandlesResult Iron_mlnative_script_named_tensors(int64_t m, bool buffers, bool recurse);
Iron_MlNamedHandlesResult Iron_mlnative_script_named_children(int64_t m, bool recurse);
Iron_MlStatusResult Iron_mlnative_script_train(int64_t m, bool on);
bool Iron_mlnative_script_is_training(int64_t m);
Iron_MlStatusResult Iron_mlnative_script_to(int64_t m, bool has_device, int64_t device_type, int64_t device_index,
                                            bool has_dtype, int64_t dtype);
Iron_MlStatusResult Iron_mlnative_script_save(int64_t m, Iron_String path);
Iron_MlHandleResult Iron_mlnative_pickle_load(Iron_String path, int64_t device_type, int64_t device_index);
Iron_MlStatusResult Iron_mlnative_pickle_save(int64_t v, Iron_String path);
Iron_MlHandleResult Iron_mlnative_script_transform(int64_t m, int64_t what);
Iron_String Iron_mlnative_script_type_name(int64_t m);
bool Iron_mlnative_graph_executor_optimize(void);
void Iron_mlnative_set_graph_executor_optimize(bool on);

#endif /* IRON_ML_H */
