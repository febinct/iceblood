#ifndef IB_DUCKDB_CALLBACKS_H
#define IB_DUCKDB_CALLBACKS_H

#include "types.h"

// Omitted table arguments use defaults. Scalar and aggregate arguments without
// a constant bit have a type but cannot be read through get_arg_value.
typedef struct {
    ib_duck_function *fn;
    const ib_vector *args;
    uint64_t constants;
    const ib_registry *types;
    idx_t positional;
    const value_handle *defaults;
    duckdb_v2_opaque *bind;
} ib_duck_bind_input;

typedef struct {
    ib_duck_function *fn;
    duckdb_v2_opaque bind, local;
} ib_duck_scalar_state;

int32_t ib_duck_scalar_start(ib_call *call, ib_duck_scalar_state *state);
void ib_duck_release_data(duckdb_v2_opaque data);
DUCKDB_V2_ERROR ib_duck_take_data(duckdb_v2_opaque *dest, duckdb_v2_opaque *src, error_handle *err);
void ib_duck_callbacks_api(duckdb_ext_api_v2 *api);
DUCKDB_V2_ERROR ib_duck_scalar_prepare(ib_duck_function *fn, error_handle *err);

#endif
