#define _POSIX_C_SOURCE 200809L
#include "replacements.h"
#include "query.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct replacement {
    struct replacement *next;
    duckdb_replacement_callback_t callback;
    void *extra;
    duckdb_delete_callback_t destroy;
} replacement;

static void add_replacement_scan(duckdb_database db, duckdb_replacement_callback_t callback,
                                 void *extra, duckdb_delete_callback_t destroy) {
    if (!db || !callback) return;
    ib_duck_replacements *list = ib_duck_loading_replacements(db);
    replacement *r = list ? malloc(sizeof(*r)) : NULL;
    if (!r) {
        ib_duck_error(list ? "out of memory registering DuckDB replacement scan" :
                             "DuckDB replacement scan registration requires the initializing database");
        if (destroy) destroy(extra);
        return;
    }
    *r = (replacement){NULL, callback, extra, destroy};
    if (list->last) list->last->next = r;
    else list->first = r;
    list->last = r;
}

void ib_duck_replacements_close(ib_duck_replacements *list) {
    while (list->first) {
        replacement *r = list->first;
        list->first = r->next;
        if (r->destroy) r->destroy(r->extra);
        free(r);
    }
    list->last = NULL;
}

/* The callback can free values immediately, or set the function name last.
   Copy arguments as SQL constants. Nothing except an identifier and those
   constants enters the host's single table-function parser. */
typedef struct {
    char *name, *args[IB_MAX_DYNAMIC_ARGS];
    size_t count, length;
    char error[IB_ERROR_SIZE];
} request;

enum { MAX_SQL = 1 << 20 };

static char *literal(duckdb_value value) {
    if (ib_duck_is_null(value)) return strdup("NULL");
    ib_parameter p = ib_duck_parameter(value);
    if (p.tag == IB_VARCHAR || p.tag == IB_BLOB) {
        ib_string s = p.slot.bytes;
        if (s.size > MAX_SQL) return NULL;
        bool binary = p.tag == IB_BLOB;
        if (!binary && (!ib_duck_utf8(s.data, s.size) || memchr(s.data, 0, s.size))) return NULL;
        char *text = malloc(2 * s.size + 10);
        if (!text) return NULL;
        char *end = text;
        if (binary) {
            static const char digits[] = "0123456789abcdef";
            memcpy(end, "unhex('", 7);
            end += 7;
            for (size_t i = 0; i < s.size; ++i) {
                unsigned char byte = s.data[i];
                *end++ = digits[byte >> 4];
                *end++ = digits[byte & 15];
            }
            strcpy(end, "')");
        } else {
            *end++ = '\'';
            for (size_t i = 0; i < s.size; ++i) {
                if (s.data[i] == '\'') *end++ = '\'';
                *end++ = s.data[i];
            }
            *end++ = '\'';
            *end = 0;
        }
        return text;
    }
    static const char *const types[] = {
        [IB_TINYINT] = "tinyint", [IB_SMALLINT] = "smallint", [IB_INTEGER] = "integer",
        [IB_BIGINT] = "bigint", [IB_UTINYINT] = "utinyint", [IB_USMALLINT] = "usmallint",
        [IB_UINTEGER] = "uinteger", [IB_UBIGINT] = "ubigint"
    };
    char text[160];
    if (p.tag < sizeof(types) / sizeof(*types) && types[p.tag]) {
        if (p.tag == IB_UTINYINT || p.tag == IB_USMALLINT || p.tag == IB_UINTEGER || p.tag == IB_UBIGINT)
            snprintf(text, sizeof(text), "(%" PRIu64 ")::%s", p.slot.bits, types[p.tag]);
        else snprintf(text, sizeof(text), "(%" PRId64 ")::%s", p.slot.number, types[p.tag]);
    } else switch (p.tag) {
    case IB_BOOL: return strdup(p.slot.bits ? "true" : "false");
    case IB_FLOAT: case IB_DOUBLE:
        snprintf(text, sizeof(text), "'%.17g'::%s", p.slot.real, p.tag == IB_DOUBLE ? "double" : "float");
        break;
    case IB_DATE: snprintf(text, sizeof(text), "make_date(%" PRId64 ")", p.slot.number); break;
    case IB_TIME: snprintf(text, sizeof(text), "time '00:00:00'+to_microseconds(%" PRId64 ")", p.slot.number); break;
    case IB_TIMESTAMP_S: case IB_TIMESTAMP_MS: {
        const char *type = p.tag == IB_TIMESTAMP_S ? "timestamp_s" : "timestamp_ms";
        if (p.slot.number == INT64_MAX || p.slot.number == -INT64_MAX)
            snprintf(text, sizeof(text), "'%sinfinity'::%s", p.slot.number < 0 ? "-" : "", type);
        else snprintf(text, sizeof(text), "make_timestamp(%" PRId64 ")::%s", p.slot.number, type);
        break;
    }
    case IB_TIMESTAMP: case IB_TIMESTAMP_NS: case IB_TIMESTAMPTZ:
        snprintf(text, sizeof(text), "%s(%" PRId64 ")", p.tag == IB_TIMESTAMP ? "make_timestamp" :
                 p.tag == IB_TIMESTAMP_NS ? "make_timestamp_ns" : "make_timestamptz", p.slot.number);
        break;
    case IB_INTERVAL:
        snprintf(text, sizeof(text), "to_months(%" PRId32 ")+to_days(%" PRId32 ")+to_microseconds(%" PRId64 ")",
                 p.slot.interval.months, p.slot.interval.days, p.slot.interval.micros);
        break;
    default: return NULL;
    }
    return strdup(text);
}

static void set_function_name(duckdb_replacement_scan_info info, const char *name) {
    if (!info || !name) return;
    request *q = info->internal_ptr;
    free(q->name);
    q->name = strndup(name, 4096);
    if (!q->name) ib_duck_error("out of memory copying replacement function name");
}

static void add_parameter(duckdb_replacement_scan_info info, duckdb_value value) {
    if (!info || !value) return;
    request *q = info->internal_ptr;
    if (q->count >= IB_MAX_DYNAMIC_ARGS || q->length > MAX_SQL) {
        q->length = MAX_SQL + 1;
        return;
    }
    char *arg = literal(value);
    q->args[q->count++] = arg;
    if (arg) q->length += strlen(arg) + 1;
}

static void set_error(duckdb_replacement_scan_info info, const char *error) {
    if (info && error) snprintf(((request *)info->internal_ptr)->error, IB_ERROR_SIZE, "%s", error);
}

static void emit(ib_call *call, request *q) {
    size_t n = strlen(q->name);
    if (n >= 4096 || strspn(q->name, "_ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") != n ||
        (q->name[0] >= '0' && q->name[0] <= '9')) {
        ib_duck_error("invalid DuckDB replacement function name");
        return;
    }
    size_t size = n + 3 + q->length;
    if (size > MAX_SQL) {
        ib_duck_error("DuckDB replacement exceeds 64 arguments or 1 MiB");
        return;
    }
    char *sql = malloc(size);
    if (!sql) {
        ib_duck_error("out of memory emitting DuckDB replacement");
        return;
    }
    char *end = sql + sprintf(sql, "%s(", q->name);
    for (size_t i = 0; i < q->count; ++i) {
        if (!q->args[i]) {
            free(sql);
            ib_duck_error("unsupported DuckDB replacement scan parameter");
            return;
        }
        if (i) *end++ = ',';
        end += sprintf(end, "%s", q->args[i]);
    }
    *end++ = ')';
    *end = 0;
    *(ib_string *)call->out->data = (ib_string){sql, (uint64_t)(end - sql)};
    *call->out->valid = 1;
    call->owner = sql;
    call->release = free;
}

static int32_t dispatch(ib_call *call) {
    ib_duck_scope previous = ib_duck_enter(call->error, ((ib_duck_replacements *)call->user)->config);
    ib_duck_replacements *list = call->user;
    *call->out->valid = 0;
    ib_string name = *(const ib_string *)call->args->data;
    char *table = name.size <= MAX_SQL && !memchr(name.data, 0, name.size) ? strndup(name.data, name.size) : NULL;
    if (!table) ib_duck_error("invalid DuckDB replacement scan table name");
    for (replacement *r = list->first; r && !ib_duck_failed() && !*call->out->valid; r = r->next) {
        request q = {0};
        struct _duckdb_replacement_scan_info info = {&q};
        r->callback(&info, table, r->extra);
        if (*q.error) ib_duck_error(q.error);
        if (!ib_duck_failed() && q.name && *q.name) emit(call, &q);
        for (size_t i = 0; i < q.count; ++i) free(q.args[i]);
        free(q.name);
    }
    free(table);
    return ib_duck_leave(previous);
}

ib_function ib_duck_replacements_function(ib_duck_replacements *list, const char *module) {
    static const uint64_t arg = IB_VARCHAR;
    char *p = list->name + sprintf(list->name, "duckdb_replacement_");
    for (const unsigned char *s = (const unsigned char *)module; *s; ++s) p += sprintf(p, "%02x", *s);
    return (ib_function){.name = list->name, .kind = IB_REPLACEMENT, .argc = 1, .args = &arg,
                         .result = IB_VARCHAR, .user = list, .scalar = dispatch};
}

void ib_duck_replacements_api(duckdb_ext_api_v1 *api) {
    api->duckdb_add_replacement_scan = add_replacement_scan;
    api->duckdb_replacement_scan_set_function_name = set_function_name;
    api->duckdb_replacement_scan_add_parameter = add_parameter;
    api->duckdb_replacement_scan_set_error = set_error;
}
