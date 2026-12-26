#ifndef IB_DUCKDB_V1_BRIDGE_H
#define IB_DUCKDB_V1_BRIDGE_H

#include "iceblood_extension.h"
#define DUCKDB_BUILD_STATIC_EXTENSION
#include <duckdb_extension.h>

typedef struct {
    ib_function desc;
    duckdb_type args[IB_MAX_ARGS], result;
    void *extra;
    duckdb_scalar_function_t scalar;
    duckdb_aggregate_state_size size;
    duckdb_aggregate_init_t init;
    duckdb_aggregate_update_t update;
    duckdb_aggregate_combine_t combine;
    duckdb_aggregate_finalize_t finalize;
    duckdb_aggregate_destroy_t destroy;
} ib_duck_function;

/* The first failure wins. Enter/leave bracket every call into the extension.
   Set duckdb_function_info.internal_ptr to the ib_duck_function *. */
char *ib_duck_enter(char *error);
int32_t ib_duck_leave(char *previous);
void ib_duck_error(const char *message);
bool ib_duck_failed(void);

void ib_duck_types_api(duckdb_ext_api_v1 *api);
duckdb_type ib_duck_type_id(duckdb_logical_type type);
duckdb_logical_type ib_duck_type(duckdb_type type);
char *ib_duck_alias(duckdb_logical_type type);
void ib_duck_set_alias(duckdb_logical_type type, const char *alias);
uint64_t ib_duck_map(duckdb_type type);
bool ib_duck_utf8(const char *s, idx_t n);
bool ib_duck_read_value(duckdb_value value, duckdb_type expected, void *out);
bool ib_duck_is_null(duckdb_value value);

#define IB_DUCK_VECTOR_SIZE 2048
void ib_duck_vectors_api(duckdb_ext_api_v1 *api);
int32_t ib_duck_input_slice(ib_call *call, idx_t offset, idx_t count, duckdb_data_chunk *chunk);
int32_t ib_duck_output(ib_call *call, idx_t count, duckdb_vector *out);
int32_t ib_duck_store_slice(ib_call *call, idx_t offset, idx_t count, duckdb_vector out);
void ib_duck_free_chunk(duckdb_data_chunk chunk);
void ib_duck_free_vector(duckdb_vector vector);

int32_t ib_duck_aggregate_prepare(ib_duck_function *fn);

#endif
