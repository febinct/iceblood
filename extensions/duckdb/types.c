// The unstable DuckDB 2.0 C API: logical types and their parameters.
#include "types.h"
#include "timestamp.h"
#include "vectors.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OK DUCKDB_V2_ERROR_NONE
#define ID(k) DUCKDB_V2_LOGICAL_TYPE_ID_##k
#define KIND(i, d) [IB_##i] = {ID(d), #d}

static const struct { DUCKDB_V2_LOGICAL_TYPE_ID id; const char *name; } kinds[] = {
    [0] = {ID(TYPE), "TYPE"}, [IB_ANY] = {ID(ANY), "ANY"},
    KIND(BOOL, BOOLEAN), KIND(TINYINT, TINYINT), KIND(SMALLINT, SMALLINT), KIND(INTEGER, INTEGER),
    KIND(BIGINT, BIGINT), KIND(UTINYINT, UTINYINT), KIND(USMALLINT, USMALLINT), KIND(UINTEGER, UINTEGER),
    KIND(UBIGINT, UBIGINT), KIND(FLOAT, FLOAT), KIND(DOUBLE, DOUBLE), KIND(VARCHAR, VARCHAR), KIND(BLOB, BLOB),
    KIND(DATE, DATE), KIND(TIME, TIME), KIND(TIMESTAMP, TIMESTAMP), KIND(TIMESTAMP_NS, TIMESTAMP_NS),
    [IB_TIMESTAMP_S] = {ID(TIMESTAMP_SEC), "TIMESTAMP_S"}, KIND(TIMESTAMP_MS, TIMESTAMP_MS),
    [IB_TIMESTAMPTZ] = {ID(TIMESTAMP_TZ), "TIMESTAMP WITH TIME ZONE"},
    [IB_TIMESTAMPTZ_NS] = {ID(TIMESTAMP_TZ_NS), "TIMESTAMPTZ_NS"},
    KIND(UUID, UUID), KIND(HUGEINT, HUGEINT), KIND(UHUGEINT, UHUGEINT), KIND(INTERVAL, INTERVAL),
    KIND(GEOMETRY, GEOMETRY), KIND(LIST, LIST), KIND(STRUCT, STRUCT), KIND(MAP, MAP),
};
#undef KIND

logical *ib_leaf(uint64_t kind) {
    if (kind >= IB_LIST && !ib_coarse_timestamp(kind) && kind != IB_ANY && kind != IB_GEOMETRY &&
        (!ib_decimal(kind) || IB_DECIMAL((kind >> 8) & 255, kind & 255) != kind)) return NULL;
    logical *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->handle.internal_ptr = t;
    atomic_init(&t->refs, 1);
    t->nodes = 1;
    t->kind = kind;
    return t;
}

logical *ib_retain(logical *t) {
    if (t) atomic_fetch_add_explicit(&t->refs, 1, memory_order_relaxed);
    return t;
}

void ib_release(logical *t) {
    if (!t || atomic_fetch_sub(&t->refs, 1) != 1) return;
    for (idx_t i = 0; i < t->count; ++i) {
        free(t->fields[i].name);
        ib_release(t->fields[i].child);
    }
    free(t->alias);
    free(t->crs);
    free(t->fields);
    free(t);
}

static bool valid_name(const duckdb_v2_str *s) {
    return s->len && s->len <= 4095 && ib_duck_utf8(s->ptr, s->len) && !memchr(s->ptr, 0, s->len);
}

logical *ib_composite(uint64_t kind, idx_t count, const duckdb_v2_identifier_t *names, logical *const *children) {
    if (kind != IB_LIST && kind != IB_STRUCT && kind != IB_MAP) return NULL;
    if (!count || count >= 4096 || !children || (kind == IB_STRUCT && !names) ||
        (kind == IB_LIST && count != 1) || (kind == IB_MAP && count != 2)) return NULL;
    logical *t = ib_leaf(0);
    if (!t) return NULL;
    t->kind = kind;
    t->fields = calloc(count, sizeof(member));
    if (!t->fields) goto bad;
    t->count = count;
    for (idx_t i = 0; i < count; ++i) {
        logical *child = children[i];
        if (!child || !child->kind || (child->kind == IB_ANY && kind != IB_LIST) ||
            child->depth >= 32 || t->nodes + child->nodes > 4096) goto bad;
        t->nodes += child->nodes;
        if (t->depth <= child->depth) t->depth = child->depth + 1;
        t->fields[i].child = ib_retain(child);
        if (kind != IB_STRUCT) {
            if (names && names[i].len) goto bad;
            continue;
        }
        if (!valid_name(&names[i])) goto bad;
        char *name = malloc(names[i].len + 1);
        if (!name) goto bad;
        t->fields[i].name = name;
        memcpy(name, names[i].ptr, names[i].len);
        name[names[i].len] = 0;
        for (idx_t j = 0; j < i; ++j) if (!strcasecmp(name, t->fields[j].name)) goto bad;
    }
    return t;
bad:
    ib_release(t);
    return NULL;
}

static char *copy_name(const duckdb_v2_str *name) {
    if (!name || !valid_name(name)) return NULL;
    char *s = malloc(name->len + 1);
    if (!s) return NULL;
    memcpy(s, name->ptr, name->len);
    s[name->len] = 0;
    return s;
}

static logical *geometry(const duckdb_v2_str *crs) {
    logical *t = ib_leaf(IB_GEOMETRY);
    if (t && crs && !(t->crs = copy_name(crs))) { ib_release(t); return NULL; }
    return t;
}

// Copy the root only. Immutable child handles retain nested aliases.
logical *ib_alias(logical *base, const duckdb_v2_str *name) {
    if (!base || !base->kind || base->kind == IB_ANY) return NULL;
    logical *t = ib_leaf(0);
    if (!t) return NULL;
    t->kind = base->kind;
    t->stride = base->stride;
    t->nodes = base->nodes;
    t->depth = base->depth;
    t->alias = copy_name(name);
    if (!t->alias) goto bad;
    if (base->crs && !(t->crs = copy_name(&(duckdb_v2_str){base->crs, strlen(base->crs)}))) goto bad;
    if (!base->count) return t;
    t->fields = calloc(base->count, sizeof(member));
    if (!t->fields) goto bad;
    t->count = base->count;
    for (idx_t i = 0; i < base->count; ++i) {
        const char *field = base->fields[i].name;
        if (field && !(t->fields[i].name = copy_name(&(duckdb_v2_str){field, strlen(field)}))) goto bad;
        t->fields[i].child = ib_retain(base->fields[i].child);
    }
    return t;
bad:
    ib_release(t);
    return NULL;
}

static logical *json(void) {
    logical *t = ib_leaf(IB_VARCHAR);
    logical *alias = ib_alias(t, &(duckdb_v2_str){"JSON", 4});
    ib_release(t);
    return alias;
}

static DUCKDB_V2_ERROR factory_create_type_with_alias(factory_handle factory, type_handle base,
        const duckdb_v2_identifier_t *name, type_handle *out, error_handle *err) {
    if (!factory || !out || !base) return ib_duck_error(err, "invalid type alias arguments");
    logical *t = ib_alias(ib_logical(base), name);
    if (!t) return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid DuckDB type alias");
    *out = &t->handle;
    return OK;
}

bool ib_same_storage(const logical *a, const logical *b) {
    if (a == b) return true;
    if (!a || !b || a->kind != b->kind || a->count != b->count || a->stride != b->stride) return false;
    if (strcmp(a->crs ? a->crs : "", b->crs ? b->crs : "")) return false;
    for (idx_t i = 0; i < a->count; ++i) {
        if (a->kind == IB_STRUCT && strcasecmp(a->fields[i].name, b->fields[i].name)) return false;
        if (!ib_same_type(a->fields[i].child, b->fields[i].child)) return false;
    }
    return true;
}

bool ib_same_type(const logical *a, const logical *b) {
    return a == b || (ib_same_storage(a, b) && !strcmp(a->alias ? a->alias : "", b->alias ? b->alias : ""));
}

// Nested indices only have meaning within their registry. Rebuild the
// descriptor tree when a module signature becomes a table result column.
uint64_t ib_duck_type_id(ib_registry *r, type_handle h) {
    logical *t = ib_logical(h);
    if (!t) return 0;
    if (t->kind == IB_GEOMETRY) {
        ib_field crs = {t->crs ? t->crs : "", IB_BLOB};
        return ib_registry_add(r, IB_GEOMETRY, 1, &crs);
    }
    // Only JSON over VARCHAR has a distinct host alias. In particular an
    // extension's GEOGRAPHY over BLOB need not contain WKB.
    if (t->kind == IB_VARCHAR && t->alias && !strcasecmp(t->alias, "JSON")) return IB_JSON;
    if (!t->count) return t->kind == IB_ANY ? 0 : t->kind;
    if (!r) return 0;
    ib_field *fields = calloc(t->count, sizeof(*fields));
    if (!fields) return 0;
    uint64_t tag = 0;
    for (idx_t i = 0; i < t->count; ++i) {
        fields[i].name = t->fields[i].name;
        fields[i].type = ib_duck_type_id(r, &t->fields[i].child->handle);
        if (!fields[i].type) goto done;
    }
    tag = ib_registry_add(r, t->kind, t->count, fields);
done:
    free(fields);
    return tag;
}

// A shared extension graph can include unrelated shapes in the borrowed
// registry. Only reject GEOGRAPHY if the argument tree actually uses it.
static bool has_geography(const ib_registry *r, uint64_t tag) {
    const ib_nested_type *shape = ib_registry_get(r, tag);
    if (!shape) return false;
    if (shape->kind == IB_GEOGRAPHY) return true;
    for (idx_t i = 0; i < shape->count; ++i)
        if (has_geography(r, shape->fields[i].type)) return true;
    return false;
}

// Dynamic descriptors follow the module's registered shapes. Both sets
// of fields are borrowed for this invocation. Type handles copy all names.
const ib_registry *ib_input_types(ib_duck_function *fn, const ib_call *call, ib_registry *view) {
    const ib_registry *r = fn->registry;
    // A resolved result may need additional shapes even for a nullary
    // scalar. The resolver's planning frame can have no extra shapes yet.
    bool dynamic = fn->resolve_types != NULL;
    for (idx_t i = 0; !dynamic && i < call->argc; ++i)
        dynamic = ib_any_parameter(fn->desc.args[i]) && call->args[i].type >= IB_NESTED(0) + r->count;
    if (!dynamic) return r;
    const ib_call_with_types *args = (const ib_call_with_types *)call;
    if (!args->type_count && fn->resolve_types) return r;
    if (!args->types || args->type_count > 1024 - r->count) {
        snprintf(call->error, IB_ERROR_SIZE, "invalid DuckDB ANY input types");
        return NULL;
    }
    view->count = r->count + args->type_count;
    memcpy(view->types, r->types, r->count * sizeof(*view->types));
    memcpy(view->types + r->count, args->types, args->type_count * sizeof(*view->types));
    for (idx_t i = 0; i < call->argc; ++i) {
        if (ib_any_parameter(fn->desc.args[i]) && has_geography(view, call->args[i].type)) {
            snprintf(call->error, IB_ERROR_SIZE, "DuckDB C v2 has no native GEOGRAPHY type for ANY");
            return NULL;
        }
    }
    return view;
}

logical *ib_argument(ib_duck_function *fn, const ib_registry *types, idx_t index, const ib_vector *arg) {
    if (ib_any_parameter(fn->desc.args[index])) return ib_logical(ib_duck_type(types, arg->type));
    return ib_retain(fn->arguments[index]);
}

type_handle ib_duck_type(const ib_registry *r, uint64_t tag) {
    logical *t = NULL;
    if (tag == IB_JSON) t = json();
    else if ((tag && tag < IB_LIST) || ib_coarse_timestamp(tag) || ib_decimal(tag)) t = ib_leaf(tag);
    else if (tag >= IB_NESTED(0)) {
        const ib_nested_type *s = ib_registry_get(r, tag);
        if (s && s->kind == IB_GEOMETRY) {
            const char *crs = s->fields[0].name;
            t = geometry(*crs ? &(duckdb_v2_str){crs, strlen(crs)} : NULL);
        } else if (s) {
            logical **children = calloc(s->count, sizeof(*children));
            duckdb_v2_str *names = calloc(s->count, sizeof(*names));
            if (children && names) {
                for (idx_t i = 0; i < s->count; ++i) {
                    const char *name = s->fields[i].name;
                    if (name) names[i] = (duckdb_v2_str){name, strlen(name)};
                    children[i] = ib_logical(ib_duck_type(r, s->fields[i].type));
                    if (!children[i]) break;
                }
                t = ib_composite(s->kind, s->count, names, children);
                for (idx_t i = 0; i < s->count; ++i) ib_release(children[i]);
            }
            free(children);
            free(names);
        }
    }
    return t ? &t->handle : NULL;
}

static DUCKDB_V2_ERROR logical_type_copy(type_handle type, type_handle *out, error_handle *err) {
    if (!type || !out) return ib_duck_error(err, "invalid type or output");
    *out = &ib_retain(ib_logical(type))->handle;
    return OK;
}

static DUCKDB_V2_ERROR logical_type_destroy(type_handle *type) {
    if (type) {
        ib_release(ib_logical(*type));
        *type = NULL;
    }
    return OK;
}

static DUCKDB_V2_ERROR logical_type_is_equal(type_handle a, type_handle b, bool *out, error_handle *err) {
    if (!a || !b || !out) return ib_duck_error(err, "invalid type comparison");
    *out = ib_same_type(ib_logical(a), ib_logical(b));
    return OK;
}

static DUCKDB_V2_ERROR logical_type_get_id(type_handle type, DUCKDB_V2_LOGICAL_TYPE_ID *id, error_handle *err) {
    if (!type || !id) return ib_duck_error(err, "invalid type or type id");
    uint64_t k = ib_logical(type)->kind;
    *id = ib_logical(type)->stride ? ID(ARRAY) : ib_decimal(k) ? ID(DECIMAL) : kinds[k].id;
    return OK;
}

static const char *type_name(const logical *t) {
    if (t->alias) return t->alias;
    if (t->stride) return "ARRAY";
    return ib_decimal(t->kind) ? "DECIMAL" : kinds[t->kind].name;
}

static DUCKDB_V2_ERROR logical_type_get_name(type_handle type, duckdb_v2_identifier_t *out, error_handle *err) {
    if (!type || !out) return ib_duck_error(err, "invalid type or type name");
    const char *name = type_name(ib_logical(type));
    *out = (duckdb_v2_str){name, strlen(name)};
    return OK;
}

static DUCKDB_V2_ERROR logical_type_get_param_count(type_handle type, idx_t *count, error_handle *err) {
    if (!type || !count) return ib_duck_error(err, "invalid type or parameter count");
    logical *t = ib_logical(type);
    *count = (t->stride || ib_decimal(t->kind)) ? 2 : t->crs ? 1 : t->count;
    return OK;
}

static DUCKDB_V2_ERROR factory_create_type_from_id(factory_handle factory, DUCKDB_V2_LOGICAL_TYPE_ID id,
                                                   const duckdb_v2_identifier_t *names,
                                                   const value_handle *values, idx_t count,
                                                   type_handle *out, error_handle *err) {
    if (!factory || !out || (count && !values)) return ib_duck_error(err, "invalid type factory or parameters");
    uint64_t kind = 0;
    for (size_t i = 1; i < sizeof(kinds) / sizeof(*kinds); ++i)
        if (kinds[i].name && kinds[i].id == id) kind = i;
    logical *t = NULL;
    if (!count && id == ID(ANY)) {
        t = ib_leaf(IB_ANY);
    } else if (id == ID(GEOMETRY)) {
        duckdb_v2_str crs;
        if (count == 1 && ib_varchar_param(values[0], &crs) &&
            (!names || !names->len || (names->ptr && ib_duck_same_identifier(*names, (duckdb_v2_str){"crs", 3}))))
            t = geometry(&crs);
    } else if (!count && kind && (kind < IB_LIST || ib_coarse_timestamp(kind))) {
        t = ib_leaf(kind);
    } else if (id == ID(DECIMAL) && count == 2 && (!names || (!names[0].len && !names[1].len))) {
        uint8_t width, scale;
        if (ib_decimal_param(values[0], &width) && ib_decimal_param(values[1], &scale) && IB_DECIMAL(width, scale))
            t = ib_leaf(IB_DECIMAL(width, scale));
    } else if (id == ID(ARRAY) && count == 2 && (!names || (!names[0].len && !names[1].len))) {
        logical *child = ib_type_payload(values[0]);
        idx_t stride;
        if (ib_array_param(values[1], &stride)) {
            t = ib_composite(IB_LIST, 1, NULL, &child);
            if (t) t->stride = stride;
        }
    } else if (kind >= IB_LIST && count && count < 4096) {
        logical **children = calloc(count, sizeof(*children));
        if (!children) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate type");
        for (idx_t i = 0; i < count; ++i) children[i] = ib_type_payload(values[i]);
        t = ib_composite(kind, count, names, children);
        free(children);
    } else if (!kind && id != ID(DECIMAL)) {
        return ib_duck_unsupported(err, "unsupported DuckDB logical type");
    }
    if (!t) return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid DuckDB type parameters");
    *out = &t->handle;
    return OK;
}

// Built-ins and this module's aliases arrive as views without a required
// trailing NUL.
typedef struct { const char *p, *end; factory_handle factory; } parser;

static void spaces(parser *p) {
    while (p->p < p->end && isspace((unsigned char)*p->p)) ++p->p;
}

static bool take(parser *p, char c) {
    spaces(p);
    if (p->p == p->end || *p->p != c) return false;
    ++p->p;
    return true;
}

static bool word(parser *p, const char *s) {
    spaces(p);
    size_t n = strlen(s);
    if (n > (size_t)(p->end - p->p) || strncasecmp(p->p, s, n)) return false;
    if (p->p + n < p->end && (isalnum((unsigned char)p->p[n]) || p->p[n] == '_')) return false;
    p->p += n;
    return true;
}

static unsigned number(parser *p) {
    spaces(p);
    unsigned x = 0;
    const char *start = p->p;
    while (p->p < p->end && isdigit((unsigned char)*p->p)) {
        x = 10 * x + (*p->p++ - '0');
        if (x > 38) return 39;
    }
    return start == p->p ? 39 : x;
}

static logical *parse_geometry(parser *p) {
    if (!take(p, '(')) return geometry(NULL);
    if (!take(p, '\'')) return NULL;
    char crs[4096];
    size_t n = 0;
    while (p->p < p->end) {
        char c = *p->p++;
        if (c == '\'') {
            if (p->p == p->end || *p->p != '\'')
                return take(p, ')') ? geometry(&(duckdb_v2_str){crs, n}) : NULL;
            ++p->p;
        }
        if (n == sizeof(crs) - 1) return NULL;
        crs[n++] = c;
    }
    return NULL;
}

static logical *primitive(parser *p) {
    if (word(p, "geometry")) return parse_geometry(p);
    if (word(p, "json")) return json();
    if (word(p, "any")) return ib_leaf(IB_ANY);
    static const struct { const char *name; uint64_t id; } aliases[] = {
        {"bool", IB_BOOL}, {"logical", IB_BOOL}, {"int1", IB_TINYINT}, {"int2", IB_SMALLINT},
        {"short", IB_SMALLINT}, {"int", IB_INTEGER}, {"int4", IB_INTEGER}, {"int32", IB_INTEGER},
        {"integral", IB_INTEGER}, {"signed", IB_INTEGER}, {"int16", IB_SMALLINT},
        {"int8", IB_BIGINT}, {"int64", IB_BIGINT}, {"long", IB_BIGINT}, {"oid", IB_BIGINT},
        {"uint8", IB_UTINYINT}, {"uint16", IB_USMALLINT}, {"uint32", IB_UINTEGER}, {"uint64", IB_UBIGINT},
        {"float8", IB_DOUBLE}, {"double precision", IB_DOUBLE}, {"float4", IB_FLOAT}, {"real", IB_FLOAT},
        {"text", IB_VARCHAR}, {"string", IB_VARCHAR}, {"char", IB_VARCHAR},
        {"bpchar", IB_VARCHAR}, {"nvarchar", IB_VARCHAR}, {"timestamptz", IB_TIMESTAMPTZ},
        {"binary", IB_BLOB}, {"bytea", IB_BLOB}, {"varbinary", IB_BLOB}
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); ++i)
        if (word(p, aliases[i].name)) return ib_leaf(aliases[i].id);
    if (word(p, "timestamp_s")) return ib_leaf(IB_TIMESTAMP_S);
    if (word(p, "timestamp_ms")) return ib_leaf(IB_TIMESTAMP_MS);
    if (word(p, "timestamp with time zone")) return ib_leaf(IB_TIMESTAMPTZ);
    for (size_t i = 1; i < IB_LIST; ++i) if (word(p, kinds[i].name)) return ib_leaf(i);
    if (word(p, "decimal") || word(p, "numeric")) {
        unsigned w = 18, s = 3;
        if (take(p, '(')) {
            w = number(p);
            s = take(p, ',') ? number(p) : 0;
            if (!take(p, ')') || !IB_DECIMAL(w, s)) return NULL;
        }
        return ib_leaf(IB_DECIMAL(w, s));
    }
    return NULL;
}

static char *field_name(parser *p) {
    char name[4096];
    size_t n = 0;
    if (take(p, '"')) {
        for (;;) {
            if (p->p == p->end) return NULL;
            char c = *p->p++;
            if (c == '"') {
                if (p->p == p->end || *p->p != '"') break;
                ++p->p;
            }
            if (n == sizeof(name) - 1) return NULL;
            name[n++] = c;
        }
    } else {
        if (p->p == p->end || isdigit((unsigned char)*p->p)) return NULL;
        while (p->p < p->end && (isalnum((unsigned char)*p->p) || *p->p == '_' || (unsigned char)*p->p >= 128)) {
            if (n == sizeof(name) - 1) return NULL;
            name[n++] = *p->p++;
        }
    }
    if (!n) return NULL;
    name[n] = 0;
    char *copy = malloc(n + 1);
    return copy ? memcpy(copy, name, n + 1) : NULL;
}

static logical *parse_type(parser *p, unsigned depth);

static logical *parse_fields(parser *p, unsigned depth, uint64_t kind) {
    if (!take(p, '(') || depth == 32) return NULL;
    idx_t count = 0, capacity = 0;
    logical **types = NULL, *t = NULL;
    duckdb_v2_str *names = NULL;
    do {
        if (count == 4095) goto done;
        if (count == capacity) {
            capacity = capacity ? capacity * 2 : 2;
            logical **more = realloc(types, capacity * sizeof(*types));
            if (!more) goto done;
            types = more;
            duckdb_v2_str *more_names = realloc(names, capacity * sizeof(*names));
            if (!more_names) goto done;
            names = more_names;
        }
        char *name = kind == IB_STRUCT ? field_name(p) : NULL;
        if (kind == IB_STRUCT && !name) goto done;
        names[count] = (duckdb_v2_str){name, name ? strlen(name) : 0};
        types[count] = parse_type(p, depth + 1);
        if (!types[count++]) goto done;
    } while (take(p, ','));
    if (take(p, ')')) t = ib_composite(kind, count, names, types);
done:
    for (idx_t i = 0; i < count; ++i) {
        free((void *)names[i].ptr);
        ib_release(types[i]);
    }
    free(names);
    free(types);
    return t;
}

static logical *parse_type(parser *p, unsigned depth) {
    logical *t;
    if (word(p, "struct")) t = parse_fields(p, depth, IB_STRUCT);
    else if (word(p, "map")) t = parse_fields(p, depth, IB_MAP);
    else {
        const char *start = p->p;
        t = primitive(p);
        if (!t && p->factory && p->p == start) {
            char *alias = field_name(p);
            if (alias) t = ib_lookup_alias(p->factory, &(duckdb_v2_str){alias, strlen(alias)});
            free(alias);
        }
    }
    while (t && take(p, '[')) {
        spaces(p);
        unsigned stride = 0;
        bool fixed = p->p < p->end && isdigit((unsigned char)*p->p);
        while (p->p < p->end && isdigit((unsigned char)*p->p) && stride <= 100000)
            stride = 10 * stride + (*p->p++ - '0');
        bool valid = !fixed || (stride && stride <= 100000);
        logical *list = valid && take(p, ']') ? ib_composite(IB_LIST, 1, NULL, &t) : NULL;
        if (list) list->stride = stride;
        ib_release(t);
        t = list;
    }
    return t;
}

static DUCKDB_V2_ERROR factory_create_type_from_text(factory_handle factory, const duckdb_v2_str *text,
                                                     type_handle *out, error_handle *err) {
    if (!factory || !out || !text || !text->ptr || !ib_duck_utf8(text->ptr, text->len) || memchr(text->ptr, 0, text->len))
        return ib_duck_error(err, "invalid type text or output");
    parser p = {text->ptr, text->ptr + text->len, factory};
    logical *t = parse_type(&p, 0);
    spaces(&p);
    if (!t || p.p != p.end) {
        ib_release(t);
        return ib_duck_unsupported(err, "unsupported DuckDB logical type");
    }
    *out = &t->handle;
    return OK;
}

// The by-name type factory takes an owned identifier, separate from its
// logical type parameters.
typedef duckdb_v2_qname_handle qname_handle;
typedef struct {
    struct _duckdb_v2_qname handle;
    idx_t count;
    duckdb_v2_identifier_t parts[3];
} qname;

static DUCKDB_V2_ERROR qname_create(const duckdb_v2_identifier_t *parts, idx_t n, qname_handle *out,
                                     error_handle *err) {
    if (!parts || !out || !n || n > 3) return ib_duck_error(err, "invalid qualified name");
    size_t bytes = sizeof(qname);
    for (idx_t i = 0; i < n; ++i) {
        if (!valid_name(&parts[i])) return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid identifier");
        bytes += parts[i].len + 1;
    }
    qname *q = calloc(1, bytes);
    if (!q) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate qualified name");
    char *text = (char *)(q + 1);
    q->count = n;
    for (idx_t i = 0; i < n; ++i) {
        memcpy(text, parts[i].ptr, parts[i].len);
        q->parts[i] = (duckdb_v2_identifier_t){text, parts[i].len};
        text += parts[i].len + 1;
    }
    q->handle.internal_ptr = q;
    *out = &q->handle;
    return OK;
}

static DUCKDB_V2_ERROR qname_parse(const duckdb_v2_str *name, qname_handle *out, error_handle *err) {
    if (!name || !name->ptr || !out) return ib_duck_error(err, "missing qualified name");
    parser p = {name->ptr, name->ptr + name->len, NULL};
    duckdb_v2_identifier_t parts[3];
    idx_t count = 0;
    DUCKDB_V2_ERROR status = DUCKDB_V2_ERROR_INPUT_INVALID;
    do {
        char *part = count < 3 ? field_name(&p) : NULL;
        if (!part) goto done;
        parts[count++] = (duckdb_v2_identifier_t){part, strlen(part)};
    } while (take(&p, '.'));
    if (p.p == p.end) status = qname_create(parts, count, out, err);
done:
    for (idx_t i = 0; i < count; ++i) free((void *)parts[i].ptr);
    if (status == DUCKDB_V2_ERROR_INPUT_INVALID) return ib_duck_fail(err, status, "invalid qualified name");
    return status;
}

static DUCKDB_V2_ERROR qname_destroy(qname_handle *name) {
    if (name) { free(*name); *name = NULL; }
    return OK;
}

static DUCKDB_V2_ERROR qname_get_part_count(qname_handle name, idx_t *count, error_handle *err) {
    if (!name || !count) return ib_duck_error(err, "missing qualified name or count");
    *count = ((qname *)name)->count;
    return OK;
}

static DUCKDB_V2_ERROR qname_get_part(qname_handle name, idx_t i, duckdb_v2_identifier_t *out, error_handle *err) {
    if (!name || !out) return ib_duck_error(err, "missing qualified name or part");
    if (i >= ((qname *)name)->count) return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_OUT_OF_RANGE, "missing name part");
    *out = ((qname *)name)->parts[i];
    return OK;
}

static DUCKDB_V2_ERROR factory_create_type_from_name(factory_handle factory, qname_handle name,
        const duckdb_v2_identifier_t *names, const value_handle *values, idx_t count, type_handle *out, error_handle *err) {
    if (!name || !factory || !out) return ib_duck_error(err, "missing type name, factory or result");
    qname *q = (qname *)name;
    if (q->count != 1) return ib_duck_unsupported(err, "catalog-qualified DuckDB types");
    const duckdb_v2_str *text = &q->parts[0];
    if (!count) {
        logical *alias = ib_lookup_alias(factory, text);
        if (!alias) return factory_create_type_from_text(factory, text, out, err);
        *out = &alias->handle;
        return OK;
    }
    if (!strcasecmp(text->ptr, "geometry"))
        return factory_create_type_from_id(factory, ID(GEOMETRY), names, values, count, out, err);
    const char *part = text->ptr;
    if (!strcasecmp(part, "array"))
        return factory_create_type_from_id(factory, ID(ARRAY), names, values, count, out, err);
    if (!strcasecmp(part, "decimal") || !strcasecmp(part, "numeric"))
        return factory_create_type_from_id(factory, ID(DECIMAL), names, values, count, out, err);
    for (size_t i = IB_LIST; i <= IB_MAP; ++i) {
        if (!strcasecmp(part, kinds[i].name))
            return factory_create_type_from_id(factory, kinds[i].id, names, values, count, out, err);
    }
    return ib_duck_unsupported(err, "unsupported parameterized DuckDB type");
}

typedef struct { char *out; size_t len; } text_buffer;

static void append(text_buffer *b, const char *s) {
    size_t n = strlen(s);
    if (b->out) memcpy(b->out + b->len, s, n);
    b->len += n;
}

static void render(text_buffer *b, const logical *t) {
    if (t->alias) { append(b, t->alias); return; }
    if (t->kind == IB_LIST) {
        render(b, t->fields[0].child);
        if (t->stride) {
            char size[24];
            snprintf(size, sizeof(size), "[%u]", (unsigned)t->stride);
            append(b, size);
        } else append(b, "[]");
        return;
    }
    append(b, type_name(t));
    if (t->crs) {
        append(b, "('");
        for (const char *s = t->crs; *s; ++s) {
            if (*s == '\'') append(b, "'");
            if (b->out) b->out[b->len] = *s;
            ++b->len;
        }
        append(b, "')");
    }
    if (ib_decimal(t->kind)) {
        char params[16];
        snprintf(params, sizeof(params), "(%u,%u)", (unsigned)(t->kind >> 8 & 255), (unsigned)(t->kind & 255));
        append(b, params);
    }
    if (!t->count) return;
    append(b, "(");
    for (idx_t i = 0; i < t->count; ++i) {
        if (i) append(b, ", ");
        if (t->kind == IB_STRUCT) {
            append(b, "\"");
            for (const char *s = t->fields[i].name; *s; ++s) {
                if (*s == '"') append(b, "\"");
                if (b->out) b->out[b->len] = *s;
                ++b->len;
            }
            append(b, "\" ");
        }
        render(b, t->fields[i].child);
    }
    append(b, ")");
}

static DUCKDB_V2_ERROR logical_type_to_text(type_handle type, char *out, idx_t cap, idx_t *len, error_handle *err) {
    if (!type || !len) return ib_duck_error(err, "invalid type or text length");
    text_buffer size = {0};
    render(&size, ib_logical(type));
    *len = size.len;
    if (out && cap <= *len) return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_OBJECT_SIZE, "type name buffer too small");
    if (out) {
        text_buffer b = {out, 0};
        render(&b, ib_logical(type));
        out[b.len] = 0;
    }
    return OK;
}

void ib_duck_types_api(duckdb_ext_api_v2 *api) {
#define INSTALL(name) api->duckdb_v2_##name = name
    INSTALL(qname_create);
    INSTALL(qname_parse);
    INSTALL(qname_destroy);
    INSTALL(qname_get_part_count);
    INSTALL(qname_get_part);
    INSTALL(factory_create_type_from_name);
    INSTALL(factory_create_type_from_id);
    INSTALL(factory_create_type_from_text);
    INSTALL(factory_create_type_with_alias);
    INSTALL(logical_type_destroy);
    INSTALL(logical_type_copy);
    INSTALL(logical_type_get_id);
    INSTALL(logical_type_get_name);
    INSTALL(logical_type_get_param_count);
    INSTALL(logical_type_is_equal);
    INSTALL(logical_type_to_text);
#undef INSTALL
    ib_duck_values_api(api);
}
