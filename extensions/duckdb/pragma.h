#ifndef IB_DUCK_PRAGMA_H
#define IB_DUCK_PRAGMA_H

#include <errno.h>
#include <float.h>

typedef struct {
    duckdb_v2_str name, value;
    char tag;
} pragma_literal;

static bool pragma_type(uint64_t tag) {
    return tag == IB_ANY || tag == IB_VARCHAR || tag == IB_BOOL || tag == IB_BIGINT ||
           tag == IB_INTEGER || tag == IB_DOUBLE || tag == IB_UBIGINT || (tag >= IB_TINYINT && tag <= IB_FLOAT);
}

static bool pragma_field(ib_string *payload, duckdb_v2_str *field) {
    size_t len = 0, n = 0;
    while (n < payload->size && payload->data[n] >= '0' && payload->data[n] <= '9') {
        unsigned digit = payload->data[n++] - '0';
        if (len > (SIZE_MAX - digit) / 10) return false;
        len = 10 * len + digit;
    }
    if (!n || n >= payload->size || payload->data[n++] != ':' || len > payload->size - n) return false;
    *field = (duckdb_v2_str){payload->data + n, len};
    payload->data += n + len;
    payload->size -= n + len;
    return true;
}

/* The host sends only scalar literals. Keep numbers as text until an
   overload requests a concrete type, checking range before narrowing. */
static value_handle pragma_value(logical *type, pragma_literal x, unsigned *cost) {
    uint64_t kind = type->kind;
    if (kind == IB_ANY) {
        *cost += 5;
        kind = x.tag == 'i' ? IB_BIGINT : x.tag == 'b' ? IB_BOOL : x.tag == 'd' ? IB_DOUBLE : IB_VARCHAR;
    }
    uint8_t valid = x.tag != 'n';
    union { int64_t i; uint64_t u; double d; ib_string s; } slot = {0};
    if (valid && kind == IB_VARCHAR) {
        if (x.tag != 's') return NULL;
        slot.s = (ib_string){x.value.ptr, x.value.len};
    } else if (valid) {
        char text[128], *end;
        if (!x.value.len || x.value.len >= sizeof(text)) return NULL;
        memcpy(text, x.value.ptr, x.value.len);
        text[x.value.len] = 0;
        if (x.tag == 's') *cost += 3;
        errno = 0;
        if (kind == IB_BOOL) {
            if (ib_duck_same_identifier(x.value, (duckdb_v2_str){"true", 4})) slot.i = 1;
            else if (!ib_duck_same_identifier(x.value, (duckdb_v2_str){"false", 5})) return NULL;
        } else if (kind == IB_DOUBLE || kind == IB_FLOAT) {
            slot.d = strtod(text, &end);
            if (errno || *end || !isfinite(slot.d) || (kind == IB_FLOAT && fabs(slot.d) > FLT_MAX)) return NULL;
            if (kind == IB_FLOAT) slot.d = (float)slot.d;
            *cost += x.tag == 'i' ? 3 : kind == IB_FLOAT;
        } else if (kind == IB_UBIGINT || (kind >= IB_UTINYINT && kind <= IB_UINTEGER)) {
            slot.u = strtoull(text, &end, 10);
            if (errno || *end || strchr(text, '-') || (kind == IB_UTINYINT && slot.u > UINT8_MAX) ||
                (kind == IB_USMALLINT && slot.u > UINT16_MAX) || (kind == IB_UINTEGER && slot.u > UINT32_MAX)) return NULL;
            *cost += 2;
        } else {
            slot.i = strtoll(text, &end, 10);
            if (errno || *end || (kind == IB_TINYINT && (slot.i < INT8_MIN || slot.i > INT8_MAX)) ||
                (kind == IB_SMALLINT && (slot.i < INT16_MIN || slot.i > INT16_MAX)) ||
                (kind == IB_INTEGER && (slot.i < INT32_MIN || slot.i > INT32_MAX))) return NULL;
            if (type->kind == IB_ANY && slot.i >= INT32_MIN && slot.i <= INT32_MAX) kind = IB_INTEGER;
            *cost += kind == IB_INTEGER ? 0 : kind == IB_BIGINT ? 1 : 2;
        }
    }
    logical *actual = type->kind == IB_ANY ? ib_leaf(kind) : ib_retain(type);
    value_handle value = ib_duck_value(actual, &(ib_vector){kind, &slot, &valid});
    ib_release(actual);
    return value;
}

typedef struct {
    definition *d;
    unsigned cost;
    idx_t argc, variadic, keywords;
    duckdb_v2_str names[IB_MAX_ARGS];
    value_handle values[IB_MAX_ARGS];
} pragma_binding;

static void free_pragma(pragma_binding *binding) {
    for (idx_t i = 0; i < binding->argc; ++i) ib_duck_value_destroy(&binding->values[i]);
}

static bool bind_pragma(pragma_binding *b, const pragma_literal *args, idx_t count) {
    definition *d = b->d;
    idx_t pos = 0;
    bool used[IB_MAX_ARGS] = {0};
    for (idx_t i = 0; i < d->fn.desc.argc; ++i) {
        bool rest = d->varargs && i == d->fn.positional;
        bool extra = d->kwargs && i + 1 == d->fn.desc.argc;
        if (rest || extra) {
            ++b->cost;
            for (idx_t j = 0; j < count; ++j) {
                if (used[j] || !!args[j].name.len != extra) continue;
                if (b->argc == IB_MAX_ARGS) return false;
                idx_t k = b->argc++;
                b->values[k] = pragma_value(extra ? d->kwargs : d->varargs, args[j], &b->cost);
                if (!b->values[k]) return false;
                b->names[k] = args[j].name;
                used[j] = true;
                if (extra) ++b->keywords;
                else ++b->variadic;
            }
            continue;
        }
        if (b->argc == IB_MAX_ARGS) return false;
        idx_t k = b->argc++, found = count;
        b->names[k] = d->parameters[i];
        if (i < d->fn.positional && pos < count && !args[pos].name.len) found = pos++;
        if (i >= d->fn.positional_only) {
            for (idx_t j = 0; j < count; ++j) {
                if (!args[j].name.len || !ib_duck_same_identifier(args[j].name, b->names[k])) continue;
                if (found != count || used[j]) return false;
                found = j;
            }
        }
        if (found == count) b->values[k] = ib_duck_value_copy(d->fn.defaults[i]);
        else {
            b->values[k] = pragma_value(d->fn.arguments[i], args[found], &b->cost);
            used[found] = true;
        }
        if (!b->values[k]) return false;
    }
    for (idx_t i = 0; i < count; ++i) if (!used[i]) return false;
    return true;
}

static DUCKDB_V2_ERROR pragma_function_query_set_query(duckdb_v2_pragma_function_query_info_handle info,
                                                        const duckdb_v2_str *sql, error_handle *err) {
    ib_call *call = info ? info->internal_ptr : NULL;
    if (!call || !sql || !sql->len || !sql->ptr || sql->len > (512u << 20) ||
        memchr(sql->ptr, 0, sql->len) || !ib_duck_utf8(sql->ptr, sql->len))
        return ib_duck_error(err, "invalid DuckDB PRAGMA query");
    char *data = malloc(sql->len + 1);
    if (!data) return ib_duck_error(err, "cannot allocate DuckDB PRAGMA query");
    data[0] = 'Q';
    memcpy(data + 1, sql->ptr, sql->len);
    free(call->owner);
    call->owner = data;
    call->release = free;
    *(ib_string *)call->out->data = (ib_string){data, sql->len + 1};
    *call->out->valid = 1;
    return OK;
}

static int32_t invoke_pragma(ib_call *call) {
    module *m = call->user;
    ib_string action = *(ib_string *)call->args[0].data;
    ib_string key = *(ib_string *)call->args[1].data;
    ib_string payload = *(ib_string *)call->args[2].data;
    *call->out->valid = 0;
    if (action.size != 7 || memcmp(action.data, "execute", 7)) return 1;
    pragma_literal args[IB_MAX_ARGS];
    idx_t n = 0;
    while (payload.size) {
        if (n == IB_MAX_ARGS || !pragma_field(&payload, &args[n].name) || !payload.size) goto invalid;
        args[n].tag = *payload.data++;
        --payload.size;
        if (!args[n].tag || !strchr("sidbn", args[n].tag) || !pragma_field(&payload, &args[n].value)) goto invalid;
        if (n && !args[n].name.len && args[n - 1].name.len) goto invalid;
        for (idx_t j = 0; args[n].name.len && j < n; ++j)
            if (ib_duck_same_identifier(args[n].name, args[j].name)) goto invalid;
        ++n;
    }
    pragma_binding best = {0};
    bool known = false, ambiguous = false;
    for (definition *d = m->definitions; d; d = d->next) {
        if (!d->registered || d->skipped || d->fn.desc.kind != PRAGMA_KIND ||
            !ib_duck_same_identifier((duckdb_v2_str){key.data, key.size}, (duckdb_v2_str){d->name, strlen(d->name)}))
            continue;
        known = true;
        pragma_binding trial = {.d = d};
        if (bind_pragma(&trial, args, n)) {
            if (!best.d || trial.cost < best.cost) {
                free_pragma(&best);
                best = trial;
                ambiguous = false;
                continue;
            }
            if (trial.cost == best.cost) ambiguous = true;
        }
        free_pragma(&trial);
    }
    if (!known) return 1;
    if (!best.d || ambiguous) {
        free_pragma(&best);
        snprintf(call->error, IB_ERROR_SIZE, "%s DuckDB PRAGMA overload", ambiguous ? "ambiguous" : "no matching");
        return 0;
    }
    definition *d = best.d;
    ib_duck_function fn = d->fn;
    fn.parameters = best.names;
    fn.desc.argc = best.argc - best.keywords;
    fn.keywords.count = best.keywords;
    fn.variadic = best.variadic;
    ib_duck_bind_input input = {&fn, NULL, 0, fn.registry, fn.positional, best.values, NULL};
    struct _duckdb_v2_function_bind_info info = {&input};
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    if (d->pragma_query) {
        struct _duckdb_v2_pragma_function_query_info result = {call};
        d->pragma_query(&info, &result, fn.context, &err);
        if (!*call->out->valid) ib_duck_error(&err, "DuckDB PRAGMA callback returned no query");
    } else {
        d->pragma_exec(&info, fn.context, &err);
        *(ib_string *)call->out->data = (ib_string){"E", 1};
        *call->out->valid = 1;
    }
    free_pragma(&best);
    return ib_duck_finish(call, &err);
invalid:
    snprintf(call->error, IB_ERROR_SIZE, "invalid DuckDB PRAGMA arguments");
    return 0;
}

#endif
