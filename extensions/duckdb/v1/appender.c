#include "query.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Buffer complete rows. The INSERT text contains only quoted identifiers
   and placeholders. Values follow the same path as prepared statements. */
typedef struct {
    struct _duckdb_appender handle;
    const ib_host *host;
    char *target;
    duckdb_result schema;
    ib_parameter *params;
    idx_t width, used, column, capacity, bytes;
    bool closed;
    char error[IB_ERROR_SIZE];
} appender;

static duckdb_state reject(appender *a, const char *message) {
    if (a && !*a->error) snprintf(a->error, sizeof(a->error), "%s", message ? message : "appender failed");
    return DuckDBError;
}

static const char *appender_error(duckdb_appender p) {
    appender *a = (appender *)p;
    return a && *a->error ? a->error : NULL;
}

static duckdb_error_data appender_error_data(duckdb_appender p) {
    const char *error = appender_error(p);
    return error ? ib_duck_error_data(DUCKDB_ERROR_EXECUTOR, error) : NULL;
}

static char *qualified(const char *catalog, const char *schema, const char *table) {
    const char *names[] = {catalog, schema, table};
    if (!table || !*table) return NULL;
    size_t n = 1;
    for (int i = 0; i < 3; ++i) {
        if (!names[i] || !*names[i]) continue;
        size_t size = strlen(names[i]);
        if (size >= 4096 || !ib_duck_utf8(names[i], size)) return NULL;
        n += size * 2 + 3;
    }
    char *target = malloc(n);
    if (!target) return NULL;
    char *out = target;
    for (int i = 0; i < 3; ++i) {
        if (!names[i] || !*names[i]) continue;
        if (out != target) *out++ = '.';
        *out++ = '"';
        for (const char *s = names[i]; *s; ++s) {
            if (*s == '"') *out++ = '"';
            *out++ = *s;
        }
        *out++ = '"';
    }
    *out = 0;
    return target;
}

static duckdb_state appender_create_ext(duckdb_connection con, const char *catalog, const char *schema,
                                        const char *table, duckdb_appender *out) {
    if (!out) return DuckDBError;
    appender *a = calloc(1, sizeof(*a));
    *out = a ? &a->handle : NULL;
    if (!a) return DuckDBError;
    a->host = ib_duck_host(con);
    a->target = qualified(catalog, schema, table);
    if (!a->target) return reject(a, "invalid appender target");
    char *sql = malloc(strlen(a->target) + 32);
    if (!sql) return reject(a, "out of memory describing appender target");
    sprintf(sql, "select * from %s", a->target);
    ib_duck_kind kind = {DUCKDB_STATEMENT_TYPE_SELECT, DUCKDB_RESULT_TYPE_QUERY_RESULT};
    duckdb_state state = ib_duck_sql(a->host, sql, kind, 0, NULL, &a->schema, true, NULL);
    free(sql);
    if (state != DuckDBSuccess) return reject(a, ib_duck_result_error(&a->schema));
    a->width = ib_duck_schema(&a->schema)->count;
    a->capacity = (8192 / a->width) * a->width;
    if (a->capacity > 1024 * a->width) a->capacity = 1024 * a->width;
    a->params = calloc(a->capacity, sizeof(*a->params));
    return a->params ? DuckDBSuccess : reject(a, "out of memory opening appender");
}

static duckdb_state appender_create(duckdb_connection con, const char *schema, const char *table, duckdb_appender *out) {
    return appender_create_ext(con, NULL, schema, table, out);
}

static idx_t appender_column_count(duckdb_appender p) {
    return p ? ((appender *)p)->width : 0;
}

static duckdb_logical_type appender_column_type(duckdb_appender p, idx_t i) {
    if (i >= appender_column_count(p)) return NULL;
    const ib_table_schema *schema = ib_duck_schema(&((appender *)p)->schema);
    return ib_duck_query_type(schema, schema->columns[i].type);
}

static void discard(appender *a) {
    for (idx_t i = 0; i < a->used; ++i) ib_duck_clear_slot(a->params + i);
    a->used = a->column = a->bytes = 0;
}

static duckdb_state appender_clear(duckdb_appender p) {
    appender *a = (appender *)p;
    if (!a || *a->error || a->closed) return DuckDBError;
    discard(a);
    return DuckDBSuccess;
}

static duckdb_state appender_flush(duckdb_appender p) {
    appender *a = (appender *)p;
    if (!a || *a->error || a->closed) return DuckDBError;
    if (!a->used) return DuckDBSuccess;
    if (a->column) return reject(a, "incomplete appender row");
    char *sql = malloc(strlen(a->target) + 32 + 4 * a->used);
    if (!sql) return reject(a, "out of memory flushing appender");
    char *out = sql + sprintf(sql, "insert into %s values ", a->target);
    for (idx_t i = 0; i < a->used; ++i) {
        if (i) *out++ = ',';
        if (!(i % a->width)) *out++ = '(';
        *out++ = '?';
        if (!((i + 1) % a->width)) *out++ = ')';
    }
    *out = 0;
    duckdb_result r = {0};
    ib_duck_kind kind = {DUCKDB_STATEMENT_TYPE_INSERT, DUCKDB_RESULT_TYPE_CHANGED_ROWS};
    duckdb_state state = ib_duck_submit(a->host, sql, kind, a->used, a->params, &r, false);
    if (state != DuckDBSuccess) reject(a, ib_duck_result_error(&r));
    ib_duck_destroy_result(&r);
    free(sql);
    discard(a);
    return state;
}

static duckdb_state appender_begin_row(duckdb_appender p) {
    appender *a = (appender *)p;
    if (!a || *a->error || a->closed) return DuckDBError;
    return a->column ? reject(a, "incomplete appender row") : DuckDBSuccess;
}

duckdb_state ib_duck_append(duckdb_appender p, ib_parameter v) {
    appender *a = (appender *)p;
    if (!a || *a->error || a->closed) return DuckDBError;
    if (a->column == a->width) return reject(a, "expected appender end_row");
    if (!ib_duck_set_slot(a->params + a->used, v)) return reject(a, "invalid appender value");
    if (v.tag == IB_VARCHAR || v.tag == IB_BLOB) a->bytes += v.slot.bytes.size;
    ++a->column;
    ++a->used;
    return DuckDBSuccess;
}

static duckdb_state appender_end_row(duckdb_appender p) {
    appender *a = (appender *)p;
    if (!a || *a->error || a->closed) return DuckDBError;
    if (a->column != a->width) return reject(a, "incomplete appender row");
    a->column = 0;
    return a->used == a->capacity || a->bytes >= 1024 * 1024 ? appender_flush(p) : DuckDBSuccess;
}

static duckdb_state appender_close(duckdb_appender p) {
    appender *a = (appender *)p;
    if (!a || *a->error) return DuckDBError;
    if (a->closed) return DuckDBSuccess;
    duckdb_state state = appender_flush(p);
    a->closed = true;
    return state;
}

static duckdb_state appender_destroy(duckdb_appender *handle) {
    appender *a = handle ? (appender *)*handle : NULL;
    if (!a) return DuckDBError;
    duckdb_state state = appender_close(*handle);
    discard(a);
    free(a->params);
    free(a->target);
    ib_duck_destroy_result(&a->schema);
    free(a);
    *handle = NULL;
    return state;
}

void ib_duck_appender_api(duckdb_ext_api_v1 *api) {
#define INSTALL(name) api->duckdb_##name = name
    INSTALL(appender_create);
    INSTALL(appender_create_ext);
    INSTALL(appender_column_count);
    INSTALL(appender_column_type);
    INSTALL(appender_error);
    INSTALL(appender_error_data);
    INSTALL(appender_begin_row);
    INSTALL(appender_end_row);
    INSTALL(appender_clear);
    INSTALL(appender_flush);
    INSTALL(appender_close);
    INSTALL(appender_destroy);
#undef INSTALL
}
