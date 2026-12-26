#ifndef ICEBLOOD_DUCKDB_VECTORS_H
#define ICEBLOOD_DUCKDB_VECTORS_H

#include "bridge.h"

/* Both constructors return caller-owned handles, even for an empty batch.
   Store copies all results before the caller frees the input and output. */
int32_t ib_duck_input(ib_call *call, duckdb_v2_data_chunk_handle *chunk);
int32_t ib_duck_output(ib_call *call, duckdb_v2_vector_handle *out);
int32_t ib_duck_store(ib_call *call, duckdb_v2_vector_handle out);
void ib_duck_free_chunk(duckdb_v2_data_chunk_handle chunk);
void ib_duck_free_vector(duckdb_v2_vector_handle vector);
duckdb_v2_vector_handle ib_duck_arg(duckdb_v2_data_chunk_handle chunk, idx_t index);

#endif
