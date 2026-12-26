#ifndef ICEBLOOD_DUCKDB_VECTORS_H
#define ICEBLOOD_DUCKDB_VECTORS_H

#include "bridge.h"

bool ib_duck_utf8(const char *data, idx_t n);

int32_t ib_duck_table_chunk(ib_call *call, const ib_registry *registry, const ib_field *columns,
                            struct logical *const *types, idx_t count,
                            duckdb_v2_data_chunk_handle *out);
idx_t ib_duck_chunk_size(duckdb_v2_data_chunk_handle chunk);
int32_t ib_duck_table_store(ib_call *call, duckdb_v2_data_chunk_handle chunk, idx_t offset);

/* A COPY batch owns its chunks beyond the input callback. A scan writes
   into a caller-owned chunk without invalidating its vector handles. */
int32_t ib_duck_copy_chunk(ib_call *call, const ib_registry *registry, const ib_field *columns,
                           struct logical *const *types, idx_t offset, idx_t rows,
                           duckdb_v2_data_chunk_handle *out);
bool ib_duck_chunk_matches(duckdb_v2_data_chunk_handle chunk, const duckdb_v2_logical_type_handle *types,
                           idx_t count);
DUCKDB_V2_ERROR ib_duck_scan_chunk(duckdb_v2_data_chunk_handle source, duckdb_v2_data_chunk_handle target,
                                   duckdb_v2_error_info_handle *err);
DUCKDB_V2_ERROR ib_duck_chunk_copy(duckdb_v2_factory_handle factory, duckdb_v2_data_chunk_handle handle,
                                   duckdb_v2_data_chunk_handle *out, duckdb_v2_error_info_handle *err);

/* Both constructors return caller-owned handles, even for an empty batch.
   Store copies all results before the caller frees the input and output. */
int32_t ib_duck_input(ib_call *call, ib_duck_function *fn, duckdb_v2_data_chunk_handle *chunk);
int32_t ib_duck_output(ib_call *call, ib_duck_function *fn, duckdb_v2_vector_handle *out);
int32_t ib_duck_store(ib_call *call, duckdb_v2_vector_handle out);
void ib_duck_free_chunk(duckdb_v2_data_chunk_handle chunk);
void ib_duck_free_vector(duckdb_v2_vector_handle vector);
duckdb_v2_vector_handle ib_duck_arg(duckdb_v2_data_chunk_handle chunk, idx_t index);

#endif
