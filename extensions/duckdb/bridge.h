#ifndef IB_DUCKDB_BRIDGE_H
#define IB_DUCKDB_BRIDGE_H

#include "iceblood_extension.h"
#include "shapes.h"

/* Use the official vtable, without redirecting field names to the global
   duckdb_ext_api that lives inside a loadable DuckDB extension. */
#define DUCKDB_V2_API_ALLOW_UNSTABLE 1
#define DUCKDB_BUILD_STATIC_EXTENSION
#include <duckdb_extension_v2.h>
#include "factory.h"

typedef struct {
    ib_function desc;
    ib_registry *registry;
    // Retain DuckDB aliases separately from their native storage tags.
    struct logical *arguments[IB_MAX_DYNAMIC_ARGS], *result;
    duckdb_v2_context_handle context;
    const duckdb_v2_identifier_t *parameters;
    const duckdb_v2_value_handle *defaults;
    idx_t positional, positional_only, variadic;
    // A trailing STRUCT transports arbitrary named arguments.
    struct logical *kwargs;
    ib_nested_type keywords;
    uint64_t present, null_defaults, default_tags[IB_MAX_ARGS];
    duckdb_v2_opaque user;
    duckdb_v2_scalar_function_bind_callback_fn scalar_bind;
    duckdb_v2_scalar_function_init_callback_fn scalar_init;
    duckdb_v2_scalar_function_resolve_types_callback_fn resolve_types;
    duckdb_v2_aggregate_function_bind_callback_fn aggregate_bind;
    duckdb_v2_scalar_function_exec_callback_fn exec;
    duckdb_v2_aggregate_function_size_callback_fn size;
    duckdb_v2_aggregate_function_init_callback_fn init;
    duckdb_v2_aggregate_function_update_callback_fn update;
    duckdb_v2_aggregate_function_combine_callback_fn combine;
    duckdb_v2_aggregate_function_finalize_callback_fn finalize;
    duckdb_v2_aggregate_function_destroy_callback_fn destroy;
} ib_duck_function;

static inline bool ib_duck_null_default(const ib_duck_function *fn) {
    return !(fn->desc.flags & IB_CALLED_ON_NULL) && (fn->null_defaults & ~fn->present);
}

/* A callback receives a live handle, even on success. Calls through the API
   may instead pass a pointer to NULL and take ownership of the new error. */
typedef struct {
    struct _duckdb_v2_error_info handle;
    duckdb_v2_error_info_handle previous;
    DUCKDB_V2_ERROR code;
    char *message;
    size_t length, raw_offset;
    bool owned;
} ib_duck_error_slot;

duckdb_v2_error_info_handle ib_duck_begin(ib_duck_error_slot *slot);
DUCKDB_V2_ERROR ib_duck_fail(duckdb_v2_error_info_handle *err, DUCKDB_V2_ERROR code, const char *message);
DUCKDB_V2_ERROR ib_duck_error(duckdb_v2_error_info_handle *err, const char *message);
DUCKDB_V2_ERROR ib_duck_propagate(duckdb_v2_error_info_handle *err, duckdb_v2_error_info_handle *source);
int32_t ib_duck_finish(ib_call *call, duckdb_v2_error_info_handle *err);

DUCKDB_V2_ERROR ib_duck_unsupported(duckdb_v2_error_info_handle *err, const char *message);
bool ib_duck_same_identifier(duckdb_v2_identifier_t a, duckdb_v2_identifier_t b);

duckdb_v2_factory_handle ib_duck_context_factory(duckdb_v2_context_handle ctx);
void ib_duck_vectors_api(duckdb_ext_api_v2 *api);
void ib_duck_aggregates_api(duckdb_ext_api_v2 *api);
int32_t ib_duck_scalar(ib_call *call);
DUCKDB_V2_ERROR ib_duck_aggregate_prepare(ib_duck_function *fn, duckdb_v2_error_info_handle *err);

#endif
