#ifndef IB_DUCKDB_V1_QUERY_H
#define IB_DUCKDB_V1_QUERY_H

#include "bridge.h"

typedef struct {
    duckdb_statement_type statement;
    duckdb_result_type result;
} ib_duck_kind;

duckdb_state ib_duck_sql(const ib_host *host, const char *sql, ib_duck_kind kind, idx_t count,
                         const ib_vector *params, duckdb_result *out, bool describe, const char *failure);
void ib_duck_destroy_result(duckdb_result *r);
const char *ib_duck_result_error(duckdb_result *r);
const ib_table_schema *ib_duck_schema(duckdb_result *r);
/* Borrow immutable column types while the result is alive. */
duckdb_logical_type const *ib_duck_result_types(duckdb_result *r);
duckdb_data_chunk ib_duck_fetch_chunk(duckdb_result r);
typedef struct {
    uint64_t tag;
    uint8_t valid;
    union {
        int64_t number;
        uint64_t bits;
        double real;
        ib_interval interval;
        ib_wide wide;
        ib_string bytes;
    } slot;
} ib_parameter;
ib_parameter ib_duck_parameter(duckdb_value value);
duckdb_state ib_duck_submit(const ib_host *host, const char *sql, ib_duck_kind kind, idx_t count,
                            ib_parameter *params, duckdb_result *out, bool describe);
void ib_duck_clear_slot(ib_parameter *p);
bool ib_duck_set_slot(ib_parameter *dst, ib_parameter v);
duckdb_state ib_duck_append(duckdb_appender p, ib_parameter v);
void ib_duck_appender_api(duckdb_ext_api_v1 *api);
void ib_duck_prepare_api(duckdb_ext_api_v1 *api);

#endif
