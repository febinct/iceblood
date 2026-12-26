#ifndef ICEBLOOD_DUCKDB_TABLES_H
#define ICEBLOOD_DUCKDB_TABLES_H

#include "bridge.h"

typedef struct {
    ib_dynamic_table desc;
    ib_duck_function *fn;
    idx_t positional_only;
    const char *names[IB_MAX_DYNAMIC_ARGS];
    duckdb_v2_value_handle defaults[IB_MAX_DYNAMIC_ARGS];
    duckdb_v2_table_function_bind_callback_fn bind;
    duckdb_v2_table_function_init_global_callback_fn init_global;
    duckdb_v2_table_function_init_local_callback_fn init_local;
    duckdb_v2_table_function_exec_callback_fn exec;
    duckdb_v2_table_function_claim_batch_callback_fn claim_batch;
    duckdb_v2_table_function_get_bind_info_callback_fn get_bind_info;
    bool multi_file;
    const char *reader_type, *extension;
    /* The serial scan needs neither partition metadata nor progress reports. */
    duckdb_v2_table_function_partition_data_callback_fn partition_data;
    duckdb_v2_table_function_partitioning_callback_fn partitioning;
    duckdb_v2_table_function_progress_callback_fn progress;
} ib_duck_table;

void ib_duck_tables_api(duckdb_ext_api_v2 *api);
DUCKDB_V2_ERROR ib_duck_table_prepare(ib_duck_table *table, ib_duck_function *fn,
                                       const duckdb_v2_identifier_t *parameters, duckdb_v2_error_info_handle *err);

#endif
