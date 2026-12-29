#define _POSIX_C_SOURCE 200809L
#include "query.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The host parser, not a second SQL lexer, owns statement boundaries,
   parameter counts and the distinction between writes and RETURNING. */
typedef struct {
    struct _duckdb_extracted_statements handle;
    const ib_host *host;
    ib_query_result rows;
    char error[IB_ERROR_SIZE];
} extraction;

static idx_t extract_statements(duckdb_connection con, const char *sql, duckdb_extracted_statements *out) {
    if (!out) return 0;
    extraction *x = calloc(1, sizeof(*x));
    *out = x ? &x->handle : NULL;
    if (!x) return 0;
    x->host = ib_duck_host(con);
    ib_query_result *r = &x->rows;
    if (!x->host || !x->host->extract || !sql ||
        !x->host->extract(x->host->user, sql, strlen(sql), r, x->error)) {
        if (!*x->error) strcpy(x->error, "could not extract Iceblood statements");
        return 0;
    }
    if (r->count) {
        if (r->schema.count != 3 || !r->columns || r->columns[0].type != IB_VARCHAR ||
            r->columns[1].type != IB_BIGINT || r->columns[2].type != IB_VARCHAR) {
            strcpy(x->error, "invalid Iceblood extracted statement schema");
            return 0;
        }
        for (idx_t i = 0; i < 3; ++i) {
            const ib_vector *v = r->columns + i;
            if (!v->valid || !v->data || memchr(v->valid, 0, r->count)) {
                strcpy(x->error, "invalid Iceblood extracted statement column");
                return 0;
            }
        }
    }
    return r->count;
}

static const char *extract_statements_error(duckdb_extracted_statements handle) {
    extraction *x = (extraction *)handle;
    return !x ? "invalid extracted statements" : *x->error ? x->error : NULL;
}

static void destroy_extracted(duckdb_extracted_statements *handle) {
    extraction *x = handle ? (extraction *)*handle : NULL;
    if (x) {
        if (x->rows.release) x->rows.release(x->rows.owner);
        free(x);
        *handle = NULL;
    }
}

static ib_duck_kind statement_kind(extraction *x, idx_t index) {
    ib_string name = ((ib_string *)x->rows.columns[2].data)[index];
#define KIND(text, stmt, result) \
    if (name.size == sizeof(#text) - 1 && !memcmp(name.data, #text, name.size)) \
        return (ib_duck_kind){DUCKDB_STATEMENT_TYPE_##stmt, DUCKDB_RESULT_TYPE_##result}
#define DML(stmt) KIND(stmt, stmt, CHANGED_ROWS); KIND(stmt##_RETURNING, stmt, QUERY_RESULT)
#define DDL(stmt) KIND(stmt, stmt, NOTHING)
    KIND(SELECT, SELECT, QUERY_RESULT);
    KIND(SELECT_WRITABLE, SELECT, QUERY_RESULT);
    KIND(EXPLAIN, EXPLAIN, QUERY_RESULT);
    KIND(CALL, CALL, QUERY_RESULT);
    KIND(EXECUTE, EXECUTE, QUERY_RESULT);
    KIND(CTAS, CREATE, CHANGED_ROWS);
    KIND(COPY, COPY, CHANGED_ROWS);
    DML(INSERT); DML(UPDATE); DML(DELETE); DML(MERGE_INTO);
    DDL(CREATE); DDL(ALTER); DDL(DROP); DDL(SET);
    DDL(ATTACH); DDL(DETACH); DDL(TRANSACTION); DDL(PREPARE); DDL(EXPORT); DDL(COPY_DATABASE);
#undef DDL
#undef DML
#undef KIND
    return (ib_duck_kind){DUCKDB_STATEMENT_TYPE_INVALID, DUCKDB_RESULT_TYPE_INVALID};
}

static duckdb_state query(duckdb_connection con, const char *sql, duckdb_result *out) {
    if (!out && ib_duck_alias_command(con, sql)) return DuckDBSuccess;
    const ib_host *host = ib_duck_host(con);
    ib_duck_kind kind = {DUCKDB_STATEMENT_TYPE_SELECT, DUCKDB_RESULT_TYPE_QUERY_RESULT};
    if (out && host && host->extract) {
        duckdb_extracted_statements handle = NULL;
        idx_t n = extract_statements(con, sql, &handle);
        if (n) kind = statement_kind((extraction *)handle, n - 1);
        else {
            const char *error = extract_statements_error(handle);
            duckdb_state state = ib_duck_sql(host, sql, kind, 0, NULL, out, false, error ? error : "empty SQL");
            destroy_extracted(&handle);
            return state;
        }
        destroy_extracted(&handle);
    }
    return ib_duck_sql(host, sql, kind, 0, NULL, out, false, NULL);
}

typedef struct {
    struct _duckdb_prepared_statement handle;
    const ib_host *host;
    duckdb_result schema;
    ib_duck_kind kind;
    idx_t count;
    ib_parameter *params;
    char error[IB_ERROR_SIZE];
    char sql[];
} statement;

static const ib_table_schema *schema(duckdb_prepared_statement p) {
    return p ? ib_duck_schema(&((statement *)p)->schema) : NULL;
}

static const char *prepare_error(duckdb_prepared_statement p) {
    statement *s = (statement *)p;
    if (!s) return NULL;
    return *s->error ? s->error : ib_duck_result_error(&s->schema);
}

static idx_t nparams(duckdb_prepared_statement p) {
    return schema(p) ? ((statement *)p)->count : 0;
}

static duckdb_state clear_bindings(duckdb_prepared_statement p) {
    statement *s = (statement *)p;
    if (!schema(p)) return DuckDBError;
    for (idx_t i = 0; i < s->count; ++i) ib_duck_clear_slot(s->params + i);
    *s->error = 0;
    return DuckDBSuccess;
}

static void destroy_prepare(duckdb_prepared_statement *handle) {
    statement *s = handle ? (statement *)*handle : NULL;
    if (s) {
        clear_bindings(*handle);
        free(s->params);
        ib_duck_destroy_result(&s->schema);
        free(s);
        *handle = NULL;
    }
}

/* The slot storage is stable for the duration of this synchronous call.
   A NULL placeholder during describe is distinct from a missing binding. */
duckdb_state ib_duck_submit(const ib_host *host, const char *sql, ib_duck_kind kind, idx_t count,
                            ib_parameter *params, duckdb_result *out, bool describe) {
    ib_vector *args = count ? calloc(count, sizeof(*args)) : NULL;
    const char *failure = count && !args ? "out of memory executing prepared statement" : NULL;
    for (idx_t i = 0; i < count && !failure; ++i) {
        ib_parameter *p = params + i;
        if (!p->tag && !describe) failure = "missing prepared statement parameter";
        args[i] = (ib_vector){p->tag ? p->tag : IB_INTEGER, &p->slot, &p->valid};
    }
    duckdb_state state = ib_duck_sql(host, sql, kind, count, args, out, describe, failure);
    free(args);
    return state;
}

static duckdb_state prepare_extracted_statement(duckdb_connection con, duckdb_extracted_statements handle,
                                                idx_t index, duckdb_prepared_statement *out) {
    extraction *x = (extraction *)handle;
    if (!out) return DuckDBError;
    *out = NULL;
    if (!x || *x->error || index >= x->rows.count || x->host != ib_duck_host(con)) return DuckDBError;
    ib_string sql = ((ib_string *)x->rows.columns[0].data)[index];
    idx_t count = ((uint64_t *)x->rows.columns[1].data)[index];
    if (count > 65535 || sql.size >= SIZE_MAX - sizeof(statement)) return DuckDBError;
    statement *s = calloc(1, sizeof(*s) + sql.size + 1);
    if (!s) return DuckDBError;
    *out = &s->handle;
    s->host = x->host;
    s->count = count;
    s->kind = statement_kind(x, index);
    memcpy(s->sql, sql.data, sql.size);
    if (count && !(s->params = calloc(count, sizeof(*s->params)))) {
        strcpy(s->error, "out of memory preparing statement");
        return DuckDBError;
    }
    return ib_duck_submit(s->host, s->sql, s->kind, count, s->params, &s->schema, true);
}

static duckdb_state prepare(duckdb_connection con, const char *sql, duckdb_prepared_statement *out) {
    if (!out) return DuckDBError;
    duckdb_extracted_statements x = NULL;
    idx_t n = extract_statements(con, sql, &x);
    duckdb_state state = DuckDBError;
    if (n == 1) state = prepare_extracted_statement(con, x, 0, out);
    else {
        statement *s = calloc(1, sizeof(*s));
        *out = s ? &s->handle : NULL;
        const char *error = extract_statements_error(x);
        if (s) snprintf(s->error, sizeof(s->error), "%s", error ? error : "prepare requires exactly one statement");
    }
    destroy_extracted(&x);
    return state;
}

static duckdb_statement_type prepared_statement_type(duckdb_prepared_statement p) {
    return schema(p) ? ((statement *)p)->kind.statement : DUCKDB_STATEMENT_TYPE_INVALID;
}

static idx_t prepared_statement_column_count(duckdb_prepared_statement p) {
    return schema(p) ? schema(p)->count : 0;
}

static const char *prepared_statement_column_name(duckdb_prepared_statement p, idx_t i) {
    return i < prepared_statement_column_count(p) ? strdup(schema(p)->columns[i].name) : NULL;
}

static duckdb_logical_type prepared_statement_column_logical_type(duckdb_prepared_statement p, idx_t i) {
    return i < prepared_statement_column_count(p) ? ib_duck_query_type(schema(p), schema(p)->columns[i].type) : NULL;
}

static duckdb_type prepared_statement_column_type(duckdb_prepared_statement p, idx_t i) {
    duckdb_logical_type t = prepared_statement_column_logical_type(p, i);
    duckdb_type id = ib_duck_type_id(t);
    ib_duck_destroy_type(&t);
    return id;
}

static duckdb_state execute_prepared(duckdb_prepared_statement p, duckdb_result *out) {
    if (!schema(p)) {
        if (out) *out = (duckdb_result){0};
        return DuckDBError;
    }
    statement *s = (statement *)p;
    return ib_duck_submit(s->host, s->sql, s->kind, s->count, s->params, out, false);
}

static const char *parameter_name(duckdb_prepared_statement p, idx_t i) {
    if (!i || i > nparams(p)) return NULL;
    char name[16];
    snprintf(name, sizeof(name), "%u", (unsigned)i);
    return strdup(name);
}

static duckdb_state bind_parameter_index(duckdb_prepared_statement p, idx_t *out, const char *name) {
    if (!out || !name || !*name || *name == '0' || strspn(name, "0123456789") != strlen(name)) return DuckDBError;
    unsigned long i = strtoul(name, NULL, 10);
    if (i > nparams(p)) return DuckDBError;
    *out = i;
    return DuckDBSuccess;
}

static duckdb_logical_type param_logical_type(duckdb_prepared_statement p, idx_t i) {
    if (!i || i > nparams(p)) return NULL;
    ib_parameter v = ((statement *)p)->params[i - 1];
    return v.valid ? ib_duck_query_type(schema(p), v.tag) : NULL;
}

static duckdb_type param_type(duckdb_prepared_statement p, idx_t i) {
    duckdb_logical_type type = param_logical_type(p, i);
    duckdb_type id = ib_duck_type_id(type);
    ib_duck_destroy_type(&type);
    return id;
}

void ib_duck_clear_slot(ib_parameter *p) {
    if (p->tag == IB_VARCHAR || p->tag == IB_BLOB) free((void *)p->slot.bytes.data);
    *p = (ib_parameter){0};
}

bool ib_duck_set_slot(ib_parameter *dst, ib_parameter v) {
    if (!v.tag) return false;
    if (v.tag == IB_VARCHAR || v.tag == IB_BLOB) {
        ib_string data = v.slot.bytes;
        if (data.size > UINT32_MAX || (!data.data && (data.size || v.tag == IB_VARCHAR)) ||
            (v.tag == IB_VARCHAR && !ib_duck_utf8(data.data, data.size))) return false;
        char *copy = malloc(data.size + 1);
        if (!copy) return false;
        if (data.size) memcpy(copy, data.data, data.size);
        copy[data.size] = 0;
        v.slot.bytes.data = copy;
    }
    ib_duck_clear_slot(dst);
    *dst = v;
    return true;
}

static duckdb_state bind(duckdb_prepared_statement p, idx_t i, ib_parameter v) {
    statement *s = (statement *)p;
    if (!s || !i || i > nparams(p) || !ib_duck_set_slot(s->params + i - 1, v)) {
        if (s) strcpy(s->error, "invalid prepared statement parameter");
        return DuckDBError;
    }
    *s->error = 0;
    return DuckDBSuccess;
}

#define CARRIERS(X) \
    X(boolean, bool, bool, IB_BOOL, bits, x) \
    X(int8, int8, int8_t, IB_TINYINT, number, x) X(int16, int16, int16_t, IB_SMALLINT, number, x) \
    X(int32, int32, int32_t, IB_INTEGER, number, x) X(int64, int64, int64_t, IB_BIGINT, number, x) \
    X(uint8, uint8, uint8_t, IB_UTINYINT, bits, x) X(uint16, uint16, uint16_t, IB_USMALLINT, bits, x) \
    X(uint32, uint32, uint32_t, IB_UINTEGER, bits, x) X(uint64, uint64, uint64_t, IB_UBIGINT, bits, x) \
    X(float, float, float, IB_FLOAT, real, x) X(double, double, double, IB_DOUBLE, real, x) \
    X(hugeint, hugeint, duckdb_hugeint, IB_HUGEINT, wide, ((ib_wide){x.lower, (uint64_t)x.upper})) \
    X(uhugeint, uhugeint, duckdb_uhugeint, IB_UHUGEINT, wide, ((ib_wide){x.lower, x.upper})) \
    X(date, date, duckdb_date, IB_DATE, number, x.days) X(time, time, duckdb_time, IB_TIME, number, x.micros) \
    X(timestamp, timestamp, duckdb_timestamp, IB_TIMESTAMP, number, x.micros) \
    X(interval, interval, duckdb_interval, IB_INTERVAL, interval, ((ib_interval){x.micros, x.days, x.months})) \
    X(varchar, varchar, const char *, IB_VARCHAR, bytes, ((ib_string){x, x ? strlen(x) : 0}))

#define BIND(b, a, type, id, field, expr) \
    static duckdb_state bind_##b(duckdb_prepared_statement p, idx_t i, type x) { \
        return bind(p, i, (ib_parameter){.tag = id, .valid = 1, .slot.field = expr}); \
    }
#define BOTH(b, a, type, id, field, expr) \
    BIND(b, a, type, id, field, expr) \
    static duckdb_state append_##a(duckdb_appender p, type x) { \
        return ib_duck_append(p, (ib_parameter){.tag = id, .valid = 1, .slot.field = expr}); \
    }
CARRIERS(BOTH)
BIND(timestamp_tz, _, duckdb_timestamp, IB_TIMESTAMPTZ, number, x.micros)
BIND(decimal, _, duckdb_decimal, IB_DECIMAL(x.width, x.scale), wide, ((ib_wide){x.value.lower, (uint64_t)x.value.upper}))
#undef BOTH
#undef BIND

static duckdb_state bind_null(duckdb_prepared_statement p, idx_t i) {
    return bind(p, i, (ib_parameter){.tag = IB_INTEGER});
}

static duckdb_state append_null(duckdb_appender p) {
    return ib_duck_append(p, (ib_parameter){.tag = IB_INTEGER});
}

static duckdb_state bind_value(duckdb_prepared_statement p, idx_t i, duckdb_value value) {
    return bind(p, i, ib_duck_parameter(value));
}

static duckdb_state append_value(duckdb_appender p, duckdb_value value) {
    return ib_duck_append(p, ib_duck_parameter(value));
}

#define BYTES(name, type, id) \
    static duckdb_state bind_##name(duckdb_prepared_statement p, idx_t i, type data, idx_t length) { \
        return bind(p, i, (ib_parameter){.tag = id, .valid = 1, .slot.bytes = {data, length}}); \
    } \
    static duckdb_state append_##name(duckdb_appender p, type data, idx_t length) { \
        return ib_duck_append(p, (ib_parameter){.tag = id, .valid = 1, .slot.bytes = {data, length}}); \
    }
BYTES(varchar_length, const char *, IB_VARCHAR)
BYTES(blob, const void *, IB_BLOB)
#undef BYTES

void ib_duck_prepare_api(duckdb_ext_api_v1 *api) {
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
    INSTALL(parameter_name);
    INSTALL(bind_parameter_index);
    INSTALL(param_type);
    INSTALL(param_logical_type);
    INSTALL(clear_bindings);
    INSTALL(prepared_statement_type);
    INSTALL(prepared_statement_column_count);
    INSTALL(prepared_statement_column_name);
    INSTALL(prepared_statement_column_type);
    INSTALL(prepared_statement_column_logical_type);
    INSTALL(execute_prepared);
    api->duckdb_execute_prepared_streaming = execute_prepared;
    INSTALL(bind_timestamp_tz);
    INSTALL(bind_decimal);
#define PAIR(b, a, ...) INSTALL(bind_##b); INSTALL(append_##a);
    CARRIERS(PAIR)
    PAIR(varchar_length, varchar_length, 0)
    PAIR(blob, blob, 0)
    PAIR(null, null, 0)
    PAIR(value, value, 0)
#undef PAIR
#undef INSTALL
    ib_duck_appender_api(api);
}
