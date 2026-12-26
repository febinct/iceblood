// Arrow query handles, prepared parameter metadata and detached record batches.
#define DUCKDB_EXTENSION_NAME duck_arrow_v1
#define DUCKDB_API_ALLOW_DEPRECATED 1
#include <duckdb_extension.h>
#include "../../extensions/duckdb/v1/arrow.h"

#include <stdio.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

#define CHECK(test) ((test) ? true : (fprintf(stderr, "Arrow check failed: %s\n", #test), false))

static bool startup(duckdb_connection con) {
    duckdb_arrow r = NULL;
    bool ok = CHECK(duckdb_query_arrow(con, "select missing_arrow_column", &r) == DuckDBError) &&
              CHECK(r && duckdb_query_arrow_error(r) && *duckdb_query_arrow_error(r));
    duckdb_destroy_arrow(&r);
    ok = ok && CHECK(!r) &&
         CHECK(duckdb_query(con, "create temp table arrow_rows(i bigint)", NULL) == DuckDBSuccess) &&
         CHECK(duckdb_query_arrow(con, "insert into arrow_rows values (1), (2)", &r) == DuckDBSuccess) &&
         CHECK(duckdb_arrow_rows_changed(r) == 2);
    duckdb_destroy_arrow(&r);
    struct ArrowSchema schema = {0};
    struct ArrowArray array = {0};
    duckdb_arrow_schema s = (duckdb_arrow_schema)&schema;
    duckdb_arrow_array a = (duckdb_arrow_array)&array;
    ok = ok && CHECK(duckdb_query_arrow(con, "select sum(i)::bigint as amount from arrow_rows", &r) == DuckDBSuccess) &&
         CHECK(duckdb_arrow_column_count(r) == 1 && duckdb_arrow_row_count(r) == 1 && !duckdb_arrow_rows_changed(r)) &&
         CHECK(duckdb_query_arrow_schema(r, &s) == DuckDBSuccess && schema.release) &&
         CHECK(duckdb_query_arrow_array(r, &a) == DuckDBSuccess && array.release);
    duckdb_destroy_arrow(&r);
    // Both exports must survive the query result.
    ok = ok && CHECK(schema.n_children == 1 && !strcmp(schema.children[0]->name, "amount") &&
                     !strcmp(schema.children[0]->format, "l")) &&
         CHECK(array.length == 1 && *(const int64_t *)array.children[0]->buffers[1] == 3);
    if (array.release) array.release(&array);
    if (schema.release) schema.release(&schema);
    duckdb_result result = {0};
    ok = ok && CHECK(duckdb_query(con, "select -17::bigint", &result) == DuckDBSuccess);
    duckdb_data_chunk chunk = ok ? duckdb_fetch_chunk(result) : NULL;
    if (chunk) duckdb_result_arrow_array(result, chunk, &a);
    duckdb_destroy_data_chunk(&chunk);
    duckdb_destroy_result(&result);
    ok = ok && CHECK(array.release && array.length == 1 && *(const int64_t *)array.children[0]->buffers[1] == -17);
    if (array.release) array.release(&array);
    return ok;
}

static bool sum_batches(duckdb_prepared_statement p, int64_t limit, int64_t *sum) {
    duckdb_arrow r = NULL;
    bool ok = CHECK(duckdb_bind_int64(p, 1, limit) == DuckDBSuccess) &&
              CHECK(duckdb_execute_prepared_arrow(p, &r) == DuckDBSuccess);
    idx_t rows = 0, expected = ok ? duckdb_arrow_row_count(r) : 0;
    *sum = 0;
    while (ok) {
        struct ArrowArray batch = {0};
        duckdb_arrow_array a = (duckdb_arrow_array)&batch;
        ok = CHECK(duckdb_query_arrow_array(r, &a) == DuckDBSuccess);
        if (!batch.release) break;
        ok = ok && CHECK(batch.length > 0 && batch.n_children == 1 && (idx_t)batch.length <= expected - rows);
        if (ok) {
            const struct ArrowArray *v = batch.children[0];
            const uint8_t *valid = v->buffers[0];
            const int64_t *values = v->buffers[1];
            for (int64_t i = v->offset; i < v->length + v->offset; ++i) {
                if (!valid || ((valid[i / 8] >> (i % 8)) & 1)) *sum += values[i];
            }
            rows += batch.length;
        }
        batch.release(&batch);
    }
    duckdb_destroy_arrow(&r);
    return ok && CHECK(rows == expected);
}

static void arrow_sum(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    duckdb_connection con = duckdb_scalar_function_get_extra_info(info);
    duckdb_prepared_statement p = NULL;
    struct ArrowSchema params = {0};
    duckdb_arrow_schema s = (duckdb_arrow_schema)&params;
    const char *sql = "select nullif(i, 2048)::bigint as n from range(4101) t(i) where i < ?::bigint";
    bool ok = CHECK(duckdb_prepare(con, sql, &p) == DuckDBSuccess) &&
              CHECK(duckdb_prepared_arrow_schema(p, &s) == DuckDBSuccess && params.release) &&
              CHECK(duckdb_prepared_arrow_schema(p, &s) == DuckDBSuccess && params.release) &&
              CHECK(params.n_children == 1 && !strcmp(params.children[0]->format, "n") &&
                    !strcmp(params.children[0]->name, "0"));
    if (params.release) params.release(&params);
    int64_t *limits = duckdb_vector_get_data(duckdb_data_chunk_get_vector(input, 0));
    int64_t *sums = duckdb_vector_get_data(output);
    for (idx_t i = 0; ok && i < duckdb_data_chunk_get_size(input); ++i)
        ok = sum_batches(p, limits[i], &sums[i]);
    if (!ok) duckdb_scalar_function_set_error(info, "Arrow prepared query failed");
    duckdb_destroy_prepare(&p);
}

static void close_connection(void *ptr) {
    duckdb_connection con = ptr;
    duckdb_disconnect(&con);
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    if (!startup(con)) {
        access->set_error(info, "Arrow startup checks failed");
        return false;
    }
    duckdb_connection extra = NULL;
    if (duckdb_connect(*access->get_database(info), &extra) != DuckDBSuccess) return false;
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_logical_type t = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_scalar_function_set_name(f, "v1_arrow_sum");
    duckdb_scalar_function_add_parameter(f, t);
    duckdb_scalar_function_set_return_type(f, t);
    duckdb_scalar_function_set_extra_info(f, extra, close_connection);
    duckdb_scalar_function_set_volatile(f);
    duckdb_scalar_function_set_function(f, arrow_sum);
    bool ok = duckdb_register_scalar_function(con, f) == DuckDBSuccess;
    duckdb_destroy_scalar_function(&f);
    duckdb_destroy_logical_type(&t);
    return ok;
}
