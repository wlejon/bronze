#ifndef BRONZE_C_API_H
#define BRONZE_C_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BRONZE_VERSION_MAJOR 0
#define BRONZE_VERSION_MINOR 1
#define BRONZE_VERSION_PATCH 0
#define BRONZE_VERSION_STRING "0.1.0"

#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(BRONZE_EMBED_SHARED_BUILD) || defined(BRONZE_BUILD_SHARED)
#    define BRONZE_C_API __declspec(dllexport)
#  elif defined(BRONZE_EMBED_SHARED) || defined(BRONZE_SHARED)
#    define BRONZE_C_API __declspec(dllimport)
#  else
#    define BRONZE_C_API
#  endif
#else
#  if defined(BRONZE_EMBED_SHARED_BUILD) || defined(BRONZE_BUILD_SHARED)
#    define BRONZE_C_API __attribute__((visibility("default")))
#  else
#    define BRONZE_C_API
#  endif
#endif

/* 64-bit NaN-boxed JS value. Locals on the C stack are conservatively pinned
 * by Bronze's collector across calls; values stored on the heap or across
 * turns must be held in a bronze_persistent_t. */
typedef uint64_t bronze_value_t;

typedef struct bronze_persistent_t bronze_persistent_t;
typedef struct bronze_realm_t bronze_realm_t;
typedef struct bronze_compartment_t bronze_compartment_t;

typedef struct bronze_call_result_t {
    bronze_value_t value;
    int thrown;
} bronze_call_result_t;

typedef struct bronze_eval_options_t {
    const char* filename;
    int classic_script;
    const char* const* host_globals;
    size_t host_global_count;
    const char* code_cache_dir;
} bronze_eval_options_t;

typedef bronze_value_t (*bronze_c_native_fn)(
    void* userdata,
    bronze_value_t this_val,
    const bronze_value_t* args,
    size_t argc);
typedef void (*bronze_c_finalizer_fn)(void* userdata);
typedef void (*bronze_c_compartment_job_fn)(void* arg);

typedef enum bronze_element_kind_t {
    BRONZE_ELEM_INT8 = 0,
    BRONZE_ELEM_UINT8 = 1,
    BRONZE_ELEM_UINT8_CLAMPED = 2,
    BRONZE_ELEM_INT16 = 3,
    BRONZE_ELEM_UINT16 = 4,
    BRONZE_ELEM_INT32 = 5,
    BRONZE_ELEM_UINT32 = 6,
    BRONZE_ELEM_FLOAT32 = 7,
    BRONZE_ELEM_FLOAT64 = 8,
    BRONZE_ELEM_FLOAT16 = 9,
    BRONZE_ELEM_BIGINT64 = 10,
    BRONZE_ELEM_BIGUINT64 = 11
} bronze_element_kind_t;

typedef struct bronze_typed_array_info_t {
    uint8_t* data;
    uint32_t byte_length;
    uint32_t element_count;
    uint32_t bytes_per_element;
    uint32_t element_kind;
} bronze_typed_array_info_t;

typedef enum bronze_compartment_state_t {
    BRONZE_COMPARTMENT_IDLE = 0,
    BRONZE_COMPARTMENT_YIELDED = 1,
    BRONZE_COMPARTMENT_TERMINATED = 2
} bronze_compartment_state_t;

typedef struct bronze_compartment_status_t {
    int state;
    char* uncaught;
    char* termination_reason;
    char* termination_site;
} bronze_compartment_status_t;

/* Version, runtime lifecycle & error formatting */
BRONZE_C_API const char* bronze_c_version_string(void);
BRONZE_C_API uint32_t bronze_c_abi_fingerprint(void);
BRONZE_C_API void bronze_c_setup_io(void);
BRONZE_C_API void bronze_c_install_dynamic_hooks(void);
BRONZE_C_API void bronze_c_stop_background_compiles(void);
BRONZE_C_API const char* bronze_c_last_error(void);
BRONZE_C_API void bronze_c_free_string(char* str);
BRONZE_C_API char* bronze_c_format_exception(bronze_value_t thrown);

/* Script & module evaluation / AOT caching */
BRONZE_C_API bronze_call_result_t bronze_c_eval_script(
    const char* source, size_t len, const bronze_eval_options_t* opts);
BRONZE_C_API bronze_call_result_t bronze_c_eval_file(
    const char* file_path, const bronze_eval_options_t* opts);
BRONZE_C_API int bronze_c_build_module(
    const char* source, size_t len, const bronze_eval_options_t* opts,
    const char* module_path, const char* record_path, char** err_out);
BRONZE_C_API int bronze_c_load_and_run_module(
    const char* source, size_t len, const bronze_eval_options_t* opts,
    const char* record_path, bronze_call_result_t* out_result);

/* Value constructors */
BRONZE_C_API bronze_value_t bronze_c_undefined(void);
BRONZE_C_API bronze_value_t bronze_c_null(void);
BRONZE_C_API bronze_value_t bronze_c_from_double(double d);
BRONZE_C_API bronze_value_t bronze_c_from_bool(int b);
BRONZE_C_API bronze_value_t bronze_c_from_cstr(const char* utf8);
BRONZE_C_API bronze_value_t bronze_c_from_utf8(const char* utf8, size_t len);

/* Value type predicates */
BRONZE_C_API int bronze_c_is_undefined(bronze_value_t v);
BRONZE_C_API int bronze_c_is_null(bronze_value_t v);
BRONZE_C_API int bronze_c_is_bool(bronze_value_t v);
BRONZE_C_API int bronze_c_is_number(bronze_value_t v);
BRONZE_C_API int bronze_c_is_string(bronze_value_t v);
BRONZE_C_API int bronze_c_is_object(bronze_value_t v);
BRONZE_C_API int bronze_c_is_function(bronze_value_t v);
BRONZE_C_API int bronze_c_is_symbol(bronze_value_t v);
BRONZE_C_API int bronze_c_is_bigint(bronze_value_t v);
BRONZE_C_API int bronze_c_is_promise(bronze_value_t v);
BRONZE_C_API int bronze_c_is_array_buffer(bronze_value_t v);
BRONZE_C_API int bronze_c_is_typed_array(bronze_value_t v);

/* Value conversions */
BRONZE_C_API double bronze_c_to_double(bronze_value_t v);
BRONZE_C_API int64_t bronze_c_to_int64(bronze_value_t v);
BRONZE_C_API int bronze_c_to_bool(bronze_value_t v);
BRONZE_C_API char* bronze_c_to_utf8(bronze_value_t v, size_t* out_len);

/* Objects, arrays, JSON, globals, calls & FFI-safe callback throws */
BRONZE_C_API bronze_value_t bronze_c_create_object(void);
BRONZE_C_API bronze_value_t bronze_c_create_array(uint32_t length);
BRONZE_C_API bronze_value_t bronze_c_get_property(bronze_value_t obj, const char* key);
BRONZE_C_API bronze_value_t bronze_c_set_property(bronze_value_t obj, const char* key, bronze_value_t val);
BRONZE_C_API int bronze_c_delete_property(bronze_value_t obj, const char* key);
BRONZE_C_API bronze_value_t bronze_c_get_element(bronze_value_t obj, uint32_t index);
BRONZE_C_API bronze_value_t bronze_c_set_element(bronze_value_t obj, uint32_t index, bronze_value_t val);
BRONZE_C_API bronze_call_result_t bronze_c_parse_json(const char* json_utf8, size_t len);
BRONZE_C_API void bronze_c_register_global(const char* name, bronze_value_t val);
BRONZE_C_API bronze_value_t bronze_c_make_function(
    bronze_c_native_fn fn, void* userdata, bronze_c_finalizer_fn dtor,
    uint32_t arity, const char* name);

BRONZE_C_API void bronze_c_set_pending_error(const char* message);
BRONZE_C_API void bronze_c_set_pending_type_error(const char* message);
BRONZE_C_API void bronze_c_set_pending_range_error(const char* message);
BRONZE_C_API void bronze_c_set_pending_exception(bronze_value_t value);

BRONZE_C_API bronze_call_result_t bronze_c_call(
    bronze_value_t fn, bronze_value_t this_val, const bronze_value_t* args, size_t argc);
BRONZE_C_API bronze_call_result_t bronze_c_construct(
    bronze_value_t fn, const bronze_value_t* args, size_t argc);

/* GC & persistent handles */
BRONZE_C_API bronze_persistent_t* bronze_c_persistent_new(bronze_value_t v);
BRONZE_C_API bronze_value_t bronze_c_persistent_get(const bronze_persistent_t* p);
BRONZE_C_API void bronze_c_persistent_set(bronze_persistent_t* p, bronze_value_t v);
BRONZE_C_API void bronze_c_persistent_free(bronze_persistent_t* p);
BRONZE_C_API void bronze_c_collect_garbage(void);
BRONZE_C_API void bronze_c_collect_young_garbage(void);

/* Promises & microtasks */
BRONZE_C_API bronze_value_t bronze_c_create_promise(void);
BRONZE_C_API void bronze_c_resolve_promise(bronze_value_t promise, bronze_value_t value);
BRONZE_C_API void bronze_c_reject_promise(bronze_value_t promise, bronze_value_t reason);
BRONZE_C_API void bronze_c_drain_microtasks(void);
BRONZE_C_API int bronze_c_microtasks_pending(void);

/* Typed arrays & ArrayBuffers */
BRONZE_C_API bronze_value_t bronze_c_create_array_buffer(size_t byte_length);
BRONZE_C_API bronze_value_t bronze_c_create_typed_array(uint32_t element_kind, uint32_t length);
BRONZE_C_API int bronze_c_typed_array_info(bronze_value_t v, bronze_typed_array_info_t* out);
BRONZE_C_API int bronze_c_array_buffer_info(
    bronze_value_t v, uint8_t** out_data, uint32_t* out_len);

/* Realms & compartments */
BRONZE_C_API bronze_realm_t* bronze_c_create_realm(void);
BRONZE_C_API void bronze_c_destroy_realm(bronze_realm_t* realm);
BRONZE_C_API void bronze_c_enter_realm(bronze_realm_t* realm);
BRONZE_C_API void bronze_c_exit_realm(void);
BRONZE_C_API bronze_value_t bronze_c_get_realm_global(bronze_realm_t* realm);

BRONZE_C_API bronze_compartment_t* bronze_c_create_compartment(
    bronze_realm_t* realm, double slice_ms, size_t stack_bytes, const char* name);
BRONZE_C_API void bronze_c_destroy_compartment(bronze_compartment_t* comp);
BRONZE_C_API bronze_compartment_status_t bronze_c_compartment_run(
    bronze_compartment_t* comp, bronze_c_compartment_job_fn job, void* arg);
BRONZE_C_API bronze_compartment_status_t bronze_c_compartment_resume(
    bronze_compartment_t* comp);
BRONZE_C_API void bronze_c_compartment_terminate(
    bronze_compartment_t* comp, const char* reason);
BRONZE_C_API void bronze_c_compartment_request_terminate(
    bronze_compartment_t* comp, const char* reason);
BRONZE_C_API void bronze_c_compartment_status_free(bronze_compartment_status_t* status);

#ifdef __cplusplus
}
#endif

#endif /* BRONZE_C_API_H */
