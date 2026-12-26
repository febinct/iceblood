#ifndef IB_DUCKDB_V1_VECTORS_H
#define IB_DUCKDB_V1_VECTORS_H

#define IB_DUCK_VECTOR_SIZE 2048
void ib_duck_vectors_api(duckdb_ext_api_v1 *api);
int32_t ib_duck_input_slice(ib_call *call, idx_t offset, idx_t count, duckdb_data_chunk *chunk);
int32_t ib_duck_output(ib_call *call, idx_t count, duckdb_vector *out);
int32_t ib_duck_store_slice(ib_call *call, idx_t offset, idx_t count, duckdb_vector out);
void ib_duck_free_chunk(duckdb_data_chunk chunk);
void ib_duck_free_vector(duckdb_vector vector);
/* Borrow metadata only if the physical buffer still covers count rows. */
duckdb_logical_type ib_duck_vector_type(duckdb_vector vector, idx_t count);

duckdb_data_chunk ib_duck_query_chunk(const ib_query_result *result, duckdb_logical_type *types,
                                      idx_t offset, idx_t count);
duckdb_data_chunk ib_duck_table_chunk(const ib_registry *registry, const ib_field *columns, idx_t count);
idx_t ib_duck_chunk_size(duckdb_data_chunk chunk);
int32_t ib_duck_store_chunk(ib_call *call, duckdb_data_chunk chunk, idx_t offset, idx_t count);

#endif
