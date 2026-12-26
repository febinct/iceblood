#define _POSIX_C_SOURCE 200809L
#include "bridge.h"

#include <stdlib.h>
#include <string.h>

/* The host materializes the snapshot. Results keep that snapshot until
   destroy_result; each fetched chunk owns its physical DuckDB buffers. */
typedef struct {
    ib_query_result data;
    duckdb_logical_type *types;
    idx_t next;
    enum { UNUSED, CHUNKS, LEGACY } mode;
    char error[IB_ERROR_SIZE];
} result_data;

static result_data *data_of(duckdb_result *r) {
    return r ? r->internal_data : NULL;
}

static const char *result_error(duckdb_result *r) {
    result_data *d = data_of(r);
    return d && d->error[0] ? d->error : NULL;
}

static duckdb_error_type result_error_type(duckdb_result *r) {
    return result_error(r) ? DUCKDB_ERROR_EXECUTOR : DUCKDB_ERROR_INVALID;
}

static idx_t column_count(duckdb_result *r) {
    result_data *d = data_of(r);
    return d && !d->error[0] ? d->data.schema.count : 0;
}

static idx_t row_count(duckdb_result *r) {
    result_data *d = data_of(r);
    return d && !d->error[0] ? d->data.count : 0;
}

static const char *column_name(duckdb_result *r, idx_t i) {
    return i < column_count(r) ? data_of(r)->data.schema.columns[i].name : NULL;
}

static duckdb_type column_type(duckdb_result *r, idx_t i) {
    return i < column_count(r) ? ib_duck_type_id(data_of(r)->types[i]) : DUCKDB_TYPE_INVALID;
}

static duckdb_logical_type column_logical_type(duckdb_result *r, idx_t i) {
    return i < column_count(r) ? ib_duck_clone_type(data_of(r)->types[i]) : NULL;
}

static duckdb_statement_type result_statement_type(duckdb_result r) {
    return column_count(&r) ? DUCKDB_STATEMENT_TYPE_SELECT : DUCKDB_STATEMENT_TYPE_INVALID;
}

static duckdb_result_type result_return_type(duckdb_result r) {
    return column_count(&r) ? DUCKDB_RESULT_TYPE_QUERY_RESULT : DUCKDB_RESULT_TYPE_INVALID;
}

static bool result_is_streaming(duckdb_result r) { (void)r; return false; }
static idx_t rows_changed(duckdb_result *r) { (void)r; return 0; }

static void free_column(duckdb_column *col, idx_t count) {
    void *data = col->deprecated_data;
    if (data && col->deprecated_type == DUCKDB_TYPE_VARCHAR)
        for (idx_t j = 0; j < count; ++j) free(((char **)data)[j]);
    if (data && col->deprecated_type == DUCKDB_TYPE_BLOB)
        for (idx_t j = 0; j < count; ++j) free(((duckdb_blob *)data)[j].data);
    free(data);
    free(col->deprecated_nullmask);
}

static void destroy_result(duckdb_result *r) {
    if (!r) return;
    result_data *d = data_of(r);
    if (d) {
        if (d->types) {
            for (idx_t i = 0; i < d->data.schema.count; ++i) {
                ib_duck_destroy_type(&d->types[i]);
                if (r->deprecated_columns) free_column(&r->deprecated_columns[i], d->data.count);
            }
            free(d->types);
        }
        free(r->deprecated_columns);
        if (d->data.release) d->data.release(d->data.owner);
        free(d);
    }
    *r = (duckdb_result){0};
}

static void execute(result_data *d, const ib_host *host, const char *sql, bool describe) {
    if (!host || !(describe ? host->describe : host->query) || !sql) {
        ib_duck_error("nested SQL requires a live Iceblood connection and query");
        return;
    }
    if (!(describe ? host->describe : host->query)(host->user, sql, strlen(sql), &d->data, d->error)) {
        ib_duck_error("Iceblood nested SQL failed");
        return;
    }
    const ib_table_schema *schema = &d->data.schema;
    if (!schema->count || schema->count > 1024 || !schema->columns || schema->type_count > 1024 ||
        (describe ? d->data.count != 0 : !d->data.columns)) {
        ib_duck_error("invalid Iceblood query schema");
        return;
    }
    d->types = calloc(schema->count, sizeof(*d->types));
    if (!d->types) {
        ib_duck_error("out of memory describing Iceblood query");
        return;
    }
    for (idx_t i = 0; i < schema->count; ++i) {
        const ib_vector *v = describe ? NULL : &d->data.columns[i];
        if (!schema->columns[i].name || (v && schema->columns[i].type != v->type) ||
            (v && d->data.count && (!v->data || !v->valid))) {
            ib_duck_error("invalid Iceblood query column");
            return;
        }
        d->types[i] = ib_duck_query_type(schema, schema->columns[i].type);
        if (!d->types[i]) {
            ib_duck_error("unsupported Iceblood nested SQL result type");
            return;
        }
    }
}

static duckdb_state run_sql(const ib_host *host, const char *sql, duckdb_result *out, bool describe) {
    duckdb_result r = {0};
    result_data *d = calloc(1, sizeof(*d));
    if (!d) {
        if (out) *out = r;
        ib_duck_error("out of memory creating DuckDB result");
        return DuckDBError;
    }
    r.internal_data = d;
    /* A failed query is recoverable by the caller. Keep its diagnostic
       separate from the active scalar, aggregate, bind or init callback. */
    char *previous = ib_duck_enter(d->error);
    execute(d, host, sql, describe);
    bool ok = ib_duck_leave(previous);
    if (!ok) r.deprecated_error_message = d->error;
    else {
        r.deprecated_column_count = column_count(&r);
        r.deprecated_row_count = row_count(&r);
    }
    if (out) *out = r;
    else destroy_result(&r);
    return ok ? DuckDBSuccess : DuckDBError;
}

static duckdb_state query(duckdb_connection con, const char *sql, duckdb_result *out) {
    return run_sql(ib_duck_host(con), sql, out, false);
}

/* The host parser accepts one parameterless read-only statement. Bind it
   without fetching rows, and execute against the current snapshot each
   time. Prepared handles can outlive the extracted statement array. */
typedef struct {
    const ib_host *host;
    duckdb_result schema;
    idx_t refs;
    char sql[];
} statement;

static statement *bind_statement(duckdb_connection con, const char *sql) {
    size_t n = sql ? strlen(sql) : 0;
    statement *s = n < SIZE_MAX - sizeof(*s) ? calloc(1, sizeof(*s) + n + 1) : NULL;
    if (!s) {
        ib_duck_error("out of memory preparing Iceblood query");
        return NULL;
    }
    s->refs = 1;
    s->host = ib_duck_host(con);
    if (n) memcpy(s->sql, sql, n);
    run_sql(s->host, sql, &s->schema, true);
    if (!s->schema.internal_data) {
        free(s);
        return NULL;
    }
    return s;
}

static void release_statement(statement *s) {
    if (s && !--s->refs) {
        destroy_result(&s->schema);
        free(s);
    }
}

static idx_t extract_statements(duckdb_connection con, const char *sql, duckdb_extracted_statements *out) {
    if (!out) return 0;
    *out = calloc(1, sizeof(**out));
    if (!*out) return 0;
    statement *s = bind_statement(con, sql);
    (*out)->internal_ptr = s;
    return s && column_count(&s->schema) ? 1 : 0;
}

static const char *extract_statements_error(duckdb_extracted_statements handle) {
    statement *s = handle ? handle->internal_ptr : NULL;
    return s ? result_error(&s->schema) : "invalid extracted statements";
}

static void destroy_extracted(duckdb_extracted_statements *handle) {
    if (handle && *handle) {
        release_statement((*handle)->internal_ptr);
        free(*handle);
        *handle = NULL;
    }
}

static duckdb_state prepared_handle(statement *s, duckdb_prepared_statement *out) {
    if (out) *out = s ? calloc(1, sizeof(**out)) : NULL;
    if (!out || !*out) {
        release_statement(s);
        return DuckDBError;
    }
    (*out)->internal_ptr = s;
    return column_count(&s->schema) ? DuckDBSuccess : DuckDBError;
}

static duckdb_state prepare(duckdb_connection con, const char *sql, duckdb_prepared_statement *out) {
    return prepared_handle(bind_statement(con, sql), out);
}

static duckdb_state prepare_extracted_statement(duckdb_connection con, duckdb_extracted_statements handle,
                                                idx_t index, duckdb_prepared_statement *out) {
    statement *s = handle ? handle->internal_ptr : NULL;
    if (!s || index || !s->host || s->host != ib_duck_host(con)) {
        if (out) *out = NULL;
        return DuckDBError;
    }
    ++s->refs;
    return prepared_handle(s, out);
}

static void destroy_prepare(duckdb_prepared_statement *handle) {
    if (handle && *handle) {
        release_statement((*handle)->internal_ptr);
        free(*handle);
        *handle = NULL;
    }
}

static duckdb_result *prepared_schema(duckdb_prepared_statement p) {
    statement *s = p ? p->internal_ptr : NULL;
    return s ? &s->schema : NULL;
}

static const char *prepare_error(duckdb_prepared_statement p) {
    return p ? result_error(prepared_schema(p)) : "invalid prepared statement";
}

static idx_t nparams(duckdb_prepared_statement p) { (void)p; return 0; }

static duckdb_state clear_bindings(duckdb_prepared_statement p) {
    return column_count(prepared_schema(p)) ? DuckDBSuccess : DuckDBError;
}

static duckdb_statement_type prepared_statement_type(duckdb_prepared_statement p) {
    return p ? result_statement_type(*prepared_schema(p)) : DUCKDB_STATEMENT_TYPE_INVALID;
}

static idx_t prepared_statement_column_count(duckdb_prepared_statement p) {
    return column_count(prepared_schema(p));
}

static const char *prepared_statement_column_name(duckdb_prepared_statement p, idx_t i) {
    const char *name = column_name(prepared_schema(p), i);
    return name ? strdup(name) : NULL;
}

static duckdb_type prepared_statement_column_type(duckdb_prepared_statement p, idx_t i) {
    return column_type(prepared_schema(p), i);
}

static duckdb_logical_type prepared_statement_column_logical_type(duckdb_prepared_statement p, idx_t i) {
    return column_logical_type(prepared_schema(p), i);
}

static duckdb_state execute_prepared(duckdb_prepared_statement p, duckdb_result *out) {
    if (!prepared_statement_column_count(p)) {
        if (out) *out = (duckdb_result){0};
        return DuckDBError;
    }
    statement *s = p->internal_ptr;
    return run_sql(s->host, s->sql, out, false);
}

static idx_t result_chunk_count(duckdb_result r) {
    idx_t rows = row_count(&r);
    return !rows || data_of(&r)->mode == LEGACY ? 0 : 1 + (rows - 1) / IB_DUCK_VECTOR_SIZE;
}

static duckdb_data_chunk result_get_chunk(duckdb_result r, idx_t index) {
    if (index >= result_chunk_count(r)) return NULL;
    result_data *d = data_of(&r);
    d->mode = CHUNKS;
    idx_t start = index * IB_DUCK_VECTOR_SIZE;
    idx_t count = d->data.count - start;
    if (count > IB_DUCK_VECTOR_SIZE) count = IB_DUCK_VECTOR_SIZE;
    char *previous = ib_duck_enter(d->error);
    duckdb_data_chunk chunk = ib_duck_query_chunk(&d->data, d->types, start, count);
    if (!chunk) ib_duck_error("could not convert Iceblood query chunk");
    if (!ib_duck_leave(previous)) {
        ib_duck_free_chunk(chunk);
        return NULL;
    }
    return chunk;
}

static duckdb_data_chunk fetch_chunk(duckdb_result r) {
    result_data *d = data_of(&r);
    if (!d) return NULL;
    duckdb_data_chunk chunk = result_get_chunk(r, d->next);
    if (chunk) ++d->next;
    return chunk;
}

/* The deprecated row API and chunk reads are mutually exclusive. A scalar
   getter need not materialize the full dense copy of a result column. */
static const ib_vector *legacy_column(duckdb_result *r, idx_t col) {
    if (col >= column_count(r)) return NULL;
    result_data *d = data_of(r);
    if (d->mode == CHUNKS) return NULL;
    d->mode = LEGACY;
    return &d->data.columns[col];
}

static bool value_is_null(duckdb_result *r, idx_t col, idx_t row) {
    const ib_vector *v = legacy_column(r, col);
    return v && row < row_count(r) && !v->valid[row];
}

#define GETTER(name, id, ctype) \
    static ctype value_##name(duckdb_result *r, idx_t col, idx_t row) { \
        ctype value = {0}; \
        const ib_vector *v = legacy_column(r, col); \
        if (v && row < row_count(r)) \
            ib_duck_query_value(data_of(r)->types[col], v, row, DUCKDB_TYPE_##id, &value); \
        return value; \
    }
#define VALUES(X) \
    X(boolean, BOOLEAN, bool) X(int8, TINYINT, int8_t) X(int16, SMALLINT, int16_t) \
    X(int32, INTEGER, int32_t) X(int64, BIGINT, int64_t) X(hugeint, HUGEINT, duckdb_hugeint) \
    X(uint8, UTINYINT, uint8_t) X(uint16, USMALLINT, uint16_t) X(uint32, UINTEGER, uint32_t) \
    X(uint64, UBIGINT, uint64_t) X(uhugeint, UHUGEINT, duckdb_uhugeint) X(float, FLOAT, float) \
    X(double, DOUBLE, double) X(decimal, DECIMAL, duckdb_decimal) X(date, DATE, duckdb_date) \
    X(time, TIME, duckdb_time) X(timestamp, TIMESTAMP, duckdb_timestamp) X(interval, INTERVAL, duckdb_interval) \
    X(string, VARCHAR, duckdb_string) X(blob, BLOB, duckdb_blob)
VALUES(GETTER)
#undef GETTER

static char *value_varchar(duckdb_result *r, idx_t col, idx_t row) {
    return value_string(r, col, row).data;
}

static duckdb_column *dense_column(duckdb_result *r, idx_t i) {
    const ib_vector *v = legacy_column(r, i);
    if (!v) return NULL;
    if (!r->deprecated_columns) {
        r->deprecated_columns = calloc(column_count(r), sizeof(duckdb_column));
        if (!r->deprecated_columns) goto oom;
    }
    duckdb_column *dst = &r->deprecated_columns[i];
    if (dst->deprecated_nullmask) return dst;
    duckdb_column col = {.deprecated_type = column_type(r, i), .deprecated_name = (char *)column_name(r, i)};
    idx_t n = row_count(r);
    col.deprecated_nullmask = calloc(n ? n : 1, sizeof(bool));
    if (!col.deprecated_nullmask) goto oom;
    for (idx_t j = 0; j < n; ++j) col.deprecated_nullmask[j] = !v->valid[j];
    duckdb_type id = col.deprecated_type;
    size_t stride;
    switch (id) {
#define WIDTH(name, type, ctype) case DUCKDB_TYPE_##type: stride = sizeof(ctype); break;
    VALUES(WIDTH)
#undef WIDTH
    case DUCKDB_TYPE_TIMESTAMP_TZ: case DUCKDB_TYPE_TIMESTAMP_NS: case DUCKDB_TYPE_TIMESTAMP_TZ_NS:
        id = DUCKDB_TYPE_TIMESTAMP;
        stride = sizeof(duckdb_timestamp);
        break;
    default: goto done; // No dense representation for nested columns.
    }
    if (id == DUCKDB_TYPE_DECIMAL) stride = sizeof(duckdb_hugeint);
    if (id == DUCKDB_TYPE_VARCHAR) stride = sizeof(char *);
    col.deprecated_data = calloc(n ? n : 1, stride);
    if (!col.deprecated_data) {
        free_column(&col, n);
        goto oom;
    }
    for (idx_t j = 0; j < n; ++j) {
        if (col.deprecated_nullmask[j]) continue;
        void *slot = (char *)col.deprecated_data + j * stride;
        if (id == DUCKDB_TYPE_VARCHAR) {
            *(char **)slot = value_varchar(r, i, j);
            if (!*(char **)slot) {
                free_column(&col, j);
                goto oom;
            }
        } else if (id == DUCKDB_TYPE_DECIMAL) *(duckdb_hugeint *)slot = value_decimal(r, i, j).value;
        else if (!ib_duck_query_value(data_of(r)->types[i], v, j, id, slot)) {
            free_column(&col, j);
            ib_duck_error("could not convert Iceblood query column");
            return NULL;
        }
    }
done:
    *dst = col;
    return dst;
oom:
    ib_duck_error("out of memory copying Iceblood query column");
    return NULL;
}

static void *column_data(duckdb_result *r, idx_t i) {
    duckdb_column *col = dense_column(r, i);
    return col ? col->deprecated_data : NULL;
}

static bool *nullmask_data(duckdb_result *r, idx_t i) {
    duckdb_column *col = dense_column(r, i);
    return col ? col->deprecated_nullmask : NULL;
}

static duckdb_string value_string_internal(duckdb_result *r, idx_t col, idx_t row) {
    if (column_type(r, col) != DUCKDB_TYPE_VARCHAR || row >= row_count(r)) return (duckdb_string){0};
    char **strings = column_data(r, col);
    if (!strings || !strings[row]) return (duckdb_string){0};
    const ib_string *values = data_of(r)->data.columns[col].data;
    return (duckdb_string){strings[row], values[row].size};
}

static char *value_varchar_internal(duckdb_result *r, idx_t col, idx_t row) {
    return value_string_internal(r, col, row).data;
}

void ib_duck_query_api(duckdb_ext_api_v1 *api) {
#define INSTALL(name) api->duckdb_##name = name
    INSTALL(query);
    INSTALL(extract_statements);
    INSTALL(extract_statements_error);
    INSTALL(destroy_extracted);
    INSTALL(prepare);
    INSTALL(prepare_extracted_statement);
    INSTALL(destroy_prepare);
    INSTALL(prepare_error);
    INSTALL(nparams);
    INSTALL(clear_bindings);
    INSTALL(prepared_statement_type);
    INSTALL(prepared_statement_column_count);
    INSTALL(prepared_statement_column_name);
    INSTALL(prepared_statement_column_type);
    INSTALL(prepared_statement_column_logical_type);
    INSTALL(execute_prepared);
    api->duckdb_execute_prepared_streaming = execute_prepared;
    INSTALL(destroy_result);
    INSTALL(result_error);
    INSTALL(result_error_type);
    INSTALL(column_count);
    INSTALL(column_name);
    INSTALL(column_type);
    INSTALL(column_logical_type);
    INSTALL(row_count);
    INSTALL(rows_changed);
    INSTALL(result_return_type);
    INSTALL(result_statement_type);
    INSTALL(result_is_streaming);
    INSTALL(result_get_chunk);
    INSTALL(result_chunk_count);
    INSTALL(fetch_chunk);
    api->duckdb_stream_fetch_chunk = fetch_chunk;
    INSTALL(column_data);
    INSTALL(nullmask_data);
    INSTALL(value_is_null);
    INSTALL(value_varchar);
    INSTALL(value_varchar_internal);
    INSTALL(value_string_internal);
#define SLOT(name, id, ctype) INSTALL(value_##name);
    VALUES(SLOT)
#undef SLOT
#undef INSTALL
}
