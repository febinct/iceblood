#include "query.h"
#include "../packed.h"
#include "../timestamp.h"

#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define LEAVES(X) \
    X(BOOLEAN, BOOL) X(TINYINT, TINYINT) X(SMALLINT, SMALLINT) X(INTEGER, INTEGER) X(BIGINT, BIGINT) \
    X(UTINYINT, UTINYINT) X(USMALLINT, USMALLINT) X(UINTEGER, UINTEGER) X(UBIGINT, UBIGINT) \
    X(FLOAT, FLOAT) X(DOUBLE, DOUBLE) X(VARCHAR, VARCHAR) X(BLOB, BLOB) X(DATE, DATE) X(TIME, TIME) \
    X(TIMESTAMP, TIMESTAMP) X(TIMESTAMP_TZ, TIMESTAMPTZ) \
    X(HUGEINT, HUGEINT) X(UHUGEINT, UHUGEINT) X(INTERVAL, INTERVAL) X(UUID, UUID) \
    X(TIMESTAMP_S, TIMESTAMP_S) X(TIMESTAMP_MS, TIMESTAMP_MS) \
    X(TIMESTAMP_NS, TIMESTAMP_NS) X(TIMESTAMP_TZ_NS, TIMESTAMPTZ_NS)

uint64_t ib_duck_exact_leaf(duckdb_type type) {
    switch (type) {
#define TAG(duck, native) case DUCKDB_TYPE_##duck: return IB_##native;
    LEAVES(TAG)
#undef TAG
    default: return 0;
    }
}

/* Keep the declared DuckDB type for the physical vector layout. The native
   type is the carrier used by the binder and the column interchange. */
uint64_t ib_duck_map(duckdb_type type) {
    switch (type) {
    case DUCKDB_TYPE_TINYINT:
    case DUCKDB_TYPE_SMALLINT:
    case DUCKDB_TYPE_UTINYINT:
    case DUCKDB_TYPE_USMALLINT: return IB_INTEGER;
    case DUCKDB_TYPE_UINTEGER: return IB_BIGINT;
    case DUCKDB_TYPE_FLOAT: return IB_DOUBLE;
    default: return ib_duck_exact_leaf(type);
    }
}

static void *allocate(size_t size) {
    void *ptr = calloc(1, size);
    if (!ptr) ib_duck_error("out of memory in DuckDB type or value");
    return ptr;
}

static char *copy_bytes(const void *src, size_t n) {
    if (n == SIZE_MAX || (!src && n)) return NULL;
    char *copy = allocate(n + 1);
    if (copy && n) memcpy(copy, src, n);
    return copy;
}

/* A descriptor owns snapshots of its children. Extensions can construct
   mixed signatures, destroy the original children and inspect the metadata
   even for types that have no native column representation. */
typedef struct {
    duckdb_logical_type child;
    char *name;
} member;

typedef struct {
    struct _duckdb_logical_type handle;
    duckdb_type id;
    char *alias, *crs;
    idx_t size, count;
    size_t refs;
    uint16_t nodes;
    uint8_t width, scale, depth;
    member members[];
} logical;

static logical *info(duckdb_logical_type type) {
    return type ? type->internal_ptr : NULL;
}

duckdb_type ib_duck_type_id(duckdb_logical_type type) {
    return info(type) ? info(type)->id : DUCKDB_TYPE_INVALID;
}

static logical *new_type(duckdb_type id, idx_t count) {
    if (count > (SIZE_MAX - sizeof(logical)) / sizeof(member)) return NULL;
    logical *type = allocate(sizeof(logical) + count * sizeof(member));
    if (type) {
        type->handle.internal_ptr = type;
        type->id = id;
        type->count = count;
        type->refs = 1;
        type->nodes = 1;
    }
    return type;
}

duckdb_logical_type ib_duck_type(duckdb_type id) {
    switch (id) {
    case DUCKDB_TYPE_DECIMAL: case DUCKDB_TYPE_ENUM: case DUCKDB_TYPE_LIST:
    case DUCKDB_TYPE_STRUCT: case DUCKDB_TYPE_MAP: case DUCKDB_TYPE_UNION:
    case DUCKDB_TYPE_ARRAY:
        id = DUCKDB_TYPE_INVALID;
        break;
    default:
        if ((unsigned)id > DUCKDB_TYPE_TIMESTAMP_TZ_NS) id = DUCKDB_TYPE_INVALID;
    }
    logical *type = new_type(id, 0);
    return type ? &type->handle : NULL;
}

/* Vector trees freeze one snapshot at their public boundary. Retain its
   subtrees so a referenced child can outlive the parent without copying
   every descendant and field name at every level. */
duckdb_logical_type ib_duck_retain_type(duckdb_logical_type handle) {
    if (handle) ++info(handle)->refs;
    return handle;
}

void ib_duck_destroy_type(duckdb_logical_type *handle) {
    if (!handle || !*handle) return;
    logical *type = info(*handle);
    *handle = NULL;
    if (--type->refs) return;
    for (idx_t i = 0; i < type->count; i++) {
        ib_duck_destroy_type(&type->members[i].child);
        free(type->members[i].name);
    }
    free(type->alias);
    free(type->crs);
    free(type);
}

const char *ib_duck_type_name(duckdb_logical_type handle) {
    return info(handle) ? info(handle)->alias : NULL;
}

char *ib_duck_alias(duckdb_logical_type handle) {
    const char *alias = ib_duck_type_name(handle);
    return alias ? copy_bytes(alias, strlen(alias)) : NULL;
}

static char *geometry_crs(duckdb_logical_type handle) {
    const char *crs = info(handle) ? info(handle)->crs : NULL;
    return crs ? copy_bytes(crs, strlen(crs)) : NULL;
}

void ib_duck_set_alias(duckdb_logical_type handle, const char *alias) {
    logical *type = info(handle);
    if (!type) return;
    char *copy = alias && *alias ? copy_bytes(alias, strlen(alias)) : NULL;
    free(type->alias);
    type->alias = copy;
}

duckdb_logical_type ib_duck_clone_type(duckdb_logical_type handle) {
    logical *src = info(handle);
    if (!src) return NULL;
    logical *dst = new_type(src->id, src->count);
    if (!dst) return NULL;
    duckdb_logical_type result = &dst->handle;
    dst->nodes = src->nodes;
    dst->depth = src->depth;
    dst->size = src->size;
    dst->width = src->width;
    dst->scale = src->scale;
    dst->alias = ib_duck_alias(handle);
    if (src->alias && !dst->alias) goto fail;
    dst->crs = geometry_crs(handle);
    if (src->crs && !dst->crs) goto fail;
    for (idx_t i = 0; i < src->count; i++) {
        member m = src->members[i];
        if (m.name && !(dst->members[i].name = copy_bytes(m.name, strlen(m.name)))) goto fail;
        if (m.child && !(dst->members[i].child = ib_duck_clone_type(m.child))) goto fail;
    }
    return result;
fail:
    ib_duck_destroy_type(&result);
    return NULL;
}

/* Reject oversized trees before cloning. Repeated MAP(t, t) can expand
   a small number of API calls into exponentially many descriptors. */
static bool include_child(logical *parent, logical *child) {
    if (!child || child->depth >= 32 || parent->nodes + child->nodes > 4096) return false;
    parent->nodes += child->nodes;
    if (parent->depth <= child->depth) parent->depth = child->depth + 1;
    return true;
}

static duckdb_logical_type nested(duckdb_type id, duckdb_logical_type *children, const char **names,
                                  idx_t count, idx_t size) {
    if (!count || (id != DUCKDB_TYPE_ENUM && (!children || count >= 4096))) return NULL;
    if ((id == DUCKDB_TYPE_ENUM || id == DUCKDB_TYPE_UNION || id == DUCKDB_TYPE_STRUCT) && !names) return NULL;
    logical *type = new_type(id, count);
    if (!type) return NULL;
    duckdb_logical_type result = &type->handle;
    type->size = size;
    for (idx_t i = 0; i < count; i++) {
        if (children && !include_child(type, info(children[i]))) goto fail;
        if (names) {
            if (!names[i]) goto fail;
            size_t n = strlen(names[i]);
            if (id == DUCKDB_TYPE_STRUCT) {
                if (!n || n > 4095 || !ib_duck_utf8(names[i], n)) goto fail;
                for (idx_t j = 0; j < i; ++j) if (!strcasecmp(names[i], names[j])) goto fail;
            }
            type->members[i].name = copy_bytes(names[i], n);
            if (!type->members[i].name) goto fail;
        }
        if (children && !(type->members[i].child = ib_duck_clone_type(children[i]))) goto fail;
    }
    return result;
fail:
    ib_duck_destroy_type(&result);
    return NULL;
}

static duckdb_logical_type list_type(duckdb_logical_type child) {
    return nested(DUCKDB_TYPE_LIST, &child, NULL, 1, 0);
}

static duckdb_logical_type array_type(duckdb_logical_type child, idx_t size) {
    return size && size <= 100000 ? nested(DUCKDB_TYPE_ARRAY, &child, NULL, 1, size) : NULL;
}

static duckdb_logical_type map_type(duckdb_logical_type key, duckdb_logical_type value) {
    duckdb_logical_type children[] = {key, value};
    return nested(DUCKDB_TYPE_MAP, children, NULL, 2, 0);
}

static duckdb_logical_type struct_type(duckdb_logical_type *children, const char **names, idx_t n) {
    return nested(DUCKDB_TYPE_STRUCT, children, names, n, 0);
}

idx_t ib_duck_members(duckdb_logical_type type) {
    return info(type) ? info(type)->count : 0;
}

duckdb_logical_type ib_duck_member(duckdb_logical_type type, idx_t i) {
    return i < ib_duck_members(type) ? info(type)->members[i].child : NULL;
}

duckdb_logical_type ib_duck_entry(duckdb_logical_type map) {
    if (ib_duck_type_id(map) != DUCKDB_TYPE_MAP) return NULL;
    const char *names[] = {"key", "value"};
    logical *type = new_type(DUCKDB_TYPE_STRUCT, 2);
    if (!type) return NULL;
    duckdb_logical_type result = &type->handle;
    for (idx_t i = 0; i < 2; ++i) {
        duckdb_logical_type child = ib_duck_member(map, i);
        type->members[i].name = copy_bytes(names[i], strlen(names[i]));
        if (!type->members[i].name || !include_child(type, info(child))) {
            ib_duck_destroy_type(&result);
            return NULL;
        }
        type->members[i].child = ib_duck_retain_type(child);
    }
    return result;
}

static bool same_text(const char *a, const char *b) {
    return a == b || (a && b && !strcmp(a, b));
}

bool ib_duck_equal(duckdb_logical_type a, duckdb_logical_type b) {
    if (a == b) return true;
    logical *x = info(a), *y = info(b);
    if (!x || !y || x->id != y->id || x->count != y->count || x->size != y->size ||
        x->width != y->width || x->scale != y->scale || !same_text(x->alias, y->alias) ||
        !same_text(x->crs, y->crs)) return false;
    for (idx_t i = 0; i < x->count; i++) {
        const char *left = x->members[i].name, *right = y->members[i].name;
        if (x->id == DUCKDB_TYPE_STRUCT ? strcasecmp(left, right) : !same_text(left, right)) return false;
        if (!ib_duck_equal(x->members[i].child, y->members[i].child)) return false;
    }
    return true;
}

uint64_t ib_duck_exact_tag(ib_registry *registry, duckdb_logical_type handle) {
    logical *type = info(handle);
    if (!type) return 0;
    if (type->id == DUCKDB_TYPE_VARCHAR && type->alias && !strcasecmp(type->alias, "JSON")) return IB_JSON;
    uint64_t kind;
    switch (type->id) {
    case DUCKDB_TYPE_DECIMAL: return IB_DECIMAL(type->width, type->scale);
    case DUCKDB_TYPE_ARRAY: case DUCKDB_TYPE_LIST: kind = IB_LIST; break;
    case DUCKDB_TYPE_STRUCT: kind = IB_STRUCT; break;
    case DUCKDB_TYPE_MAP: kind = IB_MAP; break;
    default: return ib_duck_exact_leaf(type->id);
    }
    ib_field *fields = allocate(type->count * sizeof(*fields));
    if (!fields) return 0;
    uint64_t tag = 0;
    for (idx_t i = 0; i < type->count; i++) {
        fields[i].name = type->members[i].name;
        fields[i].type = ib_duck_exact_tag(registry, type->members[i].child);
        if (!fields[i].type) goto done;
    }
    tag = ib_registry_add(registry, kind, type->count, fields);
done:
    free(fields);
    return tag;
}

uint64_t ib_duck_tag(ib_registry *registry, duckdb_logical_type type) {
    if (!info(type) || info(type)->alias) return ib_duck_exact_tag(registry, type);
    uint64_t tag = ib_duck_map(info(type)->id);
    return tag ? tag : ib_duck_exact_tag(registry, type);
}

static duckdb_logical_type decimal_type(uint8_t width, uint8_t scale);

static duckdb_logical_type logical_from(const ib_nested_type *types, idx_t count, uint64_t tag, unsigned depth) {
    switch (tag) {
#define LEAF(duck, native) case IB_##native: return ib_duck_type(DUCKDB_TYPE_##duck);
    LEAVES(LEAF)
#undef LEAF
    }
    if ((tag >> 16) == 1) return decimal_type((uint8_t)(tag >> 8), (uint8_t)tag);
    if (tag == IB_JSON) {
        duckdb_logical_type json = ib_duck_type(DUCKDB_TYPE_VARCHAR);
        ib_duck_set_alias(json, "JSON");
        return json;
    }
    idx_t index = tag - IB_NESTED(0);
    if (!types || index >= count || depth >= 32) return NULL;
    const ib_nested_type *shape = &types[index];
    // The CRS is part of the type. Each row contains a single WKB value.
    if (shape->kind == IB_GEOMETRY) {
        if (shape->count != 1 || !shape->fields || shape->fields[0].type != IB_BLOB) return NULL;
        logical *t = new_type(DUCKDB_TYPE_GEOMETRY, 0);
        if (!t) return NULL;
        const char *crs = shape->fields[0].name;
        if (crs && *crs && !(t->crs = copy_bytes(crs, strlen(crs)))) {
            free(t);
            return NULL;
        }
        return &t->handle;
    }
    if (!shape->fields || !shape->count || shape->count >= 4096 ||
        !(shape->kind == IB_STRUCT || (shape->kind == IB_LIST && shape->count == 1) ||
          (shape->kind == IB_MAP && shape->count == 2))) return NULL;
    duckdb_type id = shape->kind == IB_LIST ? DUCKDB_TYPE_LIST :
                     shape->kind == IB_MAP ? DUCKDB_TYPE_MAP : DUCKDB_TYPE_STRUCT;
    logical *t = new_type(id, shape->count);
    if (!t) return NULL;
    duckdb_logical_type result = &t->handle;
    for (idx_t i = 0; i < shape->count; i++) {
        ib_field f = shape->fields[i];
        t->members[i].child = logical_from(types, count, f.type, depth + 1);
        if (shape->kind == IB_STRUCT && f.name) t->members[i].name = copy_bytes(f.name, strlen(f.name));
        if (!include_child(t, info(t->members[i].child)) || (shape->kind == IB_STRUCT && !t->members[i].name)) {
            ib_duck_destroy_type(&result);
            return NULL;
        }
    }
    return result;
}

duckdb_logical_type ib_duck_logical(const ib_registry *registry, uint64_t tag) {
    return logical_from(registry ? registry->types : NULL, registry ? registry->count : 0, tag, 0);
}

duckdb_logical_type ib_duck_query_type(const ib_table_schema *schema, uint64_t tag) {
    return logical_from(schema->types, schema->type_count, tag, 0);
}

static duckdb_logical_type union_type(duckdb_logical_type *children, const char **names, idx_t n) {
    return n <= UINT8_MAX + 1u ? nested(DUCKDB_TYPE_UNION, children, names, n, 0) : NULL;
}

static duckdb_logical_type enum_type(const char **names, idx_t n) {
    return n <= UINT32_MAX ? nested(DUCKDB_TYPE_ENUM, NULL, names, n, 0) : NULL;
}

static idx_t member_count(duckdb_logical_type t, duckdb_type id) {
    return ib_duck_type_id(t) == id ? info(t)->count : 0;
}

static duckdb_logical_type child_type(duckdb_logical_type t, duckdb_type id, idx_t i) {
    return i < member_count(t, id) ? ib_duck_clone_type(info(t)->members[i].child) : NULL;
}

static char *child_name(duckdb_logical_type t, duckdb_type id, idx_t i) {
    if (i >= member_count(t, id)) return NULL;
    const char *name = info(t)->members[i].name;
    return copy_bytes(name, strlen(name));
}

static duckdb_logical_type list_child(duckdb_logical_type t) { return child_type(t, DUCKDB_TYPE_LIST, 0); }
static duckdb_logical_type array_child(duckdb_logical_type t) { return child_type(t, DUCKDB_TYPE_ARRAY, 0); }
static duckdb_logical_type map_key(duckdb_logical_type t) { return child_type(t, DUCKDB_TYPE_MAP, 0); }
static duckdb_logical_type map_value(duckdb_logical_type t) { return child_type(t, DUCKDB_TYPE_MAP, 1); }
idx_t ib_duck_array_size(duckdb_logical_type t) { return ib_duck_type_id(t) == DUCKDB_TYPE_ARRAY ? info(t)->size : 0; }
static idx_t struct_count(duckdb_logical_type t) { return member_count(t, DUCKDB_TYPE_STRUCT); }
static idx_t union_count(duckdb_logical_type t) { return member_count(t, DUCKDB_TYPE_UNION); }
static uint32_t enum_count(duckdb_logical_type t) { return (uint32_t)member_count(t, DUCKDB_TYPE_ENUM); }
static char *struct_name(duckdb_logical_type t, idx_t i) { return child_name(t, DUCKDB_TYPE_STRUCT, i); }
static char *union_name(duckdb_logical_type t, idx_t i) { return child_name(t, DUCKDB_TYPE_UNION, i); }
static char *enum_name(duckdb_logical_type t, idx_t i) { return child_name(t, DUCKDB_TYPE_ENUM, i); }
static duckdb_logical_type struct_child(duckdb_logical_type t, idx_t i) { return child_type(t, DUCKDB_TYPE_STRUCT, i); }
static duckdb_logical_type union_child(duckdb_logical_type t, idx_t i) { return child_type(t, DUCKDB_TYPE_UNION, i); }

static duckdb_type enum_storage(duckdb_logical_type t) {
    uint32_t n = enum_count(t);
    if (!n) return DUCKDB_TYPE_INVALID;
    return n <= UINT8_MAX ? DUCKDB_TYPE_UTINYINT : n <= UINT16_MAX ? DUCKDB_TYPE_USMALLINT : DUCKDB_TYPE_UINTEGER;
}

static duckdb_logical_type decimal_type(uint8_t width, uint8_t scale) {
    if (!width || width > 38 || scale > width) return NULL;
    logical *type = new_type(DUCKDB_TYPE_DECIMAL, 0);
    if (!type) return NULL;
    type->width = width;
    type->scale = scale;
    return &type->handle;
}

static uint8_t decimal_width(duckdb_logical_type t) { return info(t) ? info(t)->width : 0; }
static uint8_t decimal_scale(duckdb_logical_type t) { return info(t) ? info(t)->scale : 0; }

duckdb_type ib_duck_decimal_storage(duckdb_logical_type t) {
    uint8_t width = decimal_width(t);
    if (!width) return DUCKDB_TYPE_INVALID;
    if (width <= 4) return DUCKDB_TYPE_SMALLINT;
    if (width <= 9) return DUCKDB_TYPE_INTEGER;
    return width <= 18 ? DUCKDB_TYPE_BIGINT : DUCKDB_TYPE_HUGEINT;
}

bool ib_duck_utf8(const char *s, idx_t n) {
    if (!s) return n == 0;
    const unsigned char *p = (const unsigned char *)s;
    for (idx_t i = 0; i < n;) {
        unsigned c = p[i++];
        if (c < 0x80) continue;
        if (c < 0xc2 || c > 0xf4) return false;
        unsigned extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (extra > n - i) return false;
        /* Exclude overlong encodings, surrogates and code points > U+10FFFF. */
        if ((c == 0xe0 && p[i] < 0xa0) || (c == 0xed && p[i] >= 0xa0) ||
            (c == 0xf0 && p[i] < 0x90) || (c == 0xf4 && p[i] >= 0x90)) return false;
        while (extra--) if ((p[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

typedef __int128 i128;
typedef unsigned __int128 u128;

static i128 unpack(duckdb_hugeint x) {
    return (i128)x.upper * ((i128)1 << 64) + x.lower;
}

static duckdb_hugeint pack(i128 x) {
    return (duckdb_hugeint){(uint64_t)x, (int64_t)(x >> 64)};
}

static double huge_to_double(duckdb_hugeint x) { return (double)unpack(x); }
static double uhuge_to_double(duckdb_uhugeint x) { return (double)(((u128)x.upper << 64) | x.lower); }

static duckdb_hugeint double_to_huge(double x) {
    return pack(x >= -0x1p127 && x < 0x1p127 ? (i128)x : 0);
}

static duckdb_uhugeint double_to_uhuge(double x) {
    u128 n = x >= 0 && x < 0x1p128 ? (u128)x : 0;
    return (duckdb_uhugeint){(uint64_t)n, (uint64_t)(n >> 64)};
}

static i128 power10(uint8_t scale) {
    i128 n = 1;
    for (uint8_t i = 0; i < scale; i++) n *= 10;
    return n;
}

static double decimal_to_double(duckdb_decimal x) {
    return x.scale <= 38 ? huge_to_double(x.value) / (double)power10(x.scale) : 0;
}

static duckdb_decimal double_to_decimal(double x, uint8_t width, uint8_t scale) {
    if (!width || width > 38 || scale > width) return (duckdb_decimal){0};
    double rounded = round(x * (double)power10(scale));
    i128 limit = power10(width);
    if (!(rounded > -(double)limit && rounded < (double)limit)) return (duckdb_decimal){0};
    return (duckdb_decimal){width, scale, pack((i128)rounded)};
}

/* The type returned by get_value_type is borrowed. Separate variable-length
   payloads from the numeric union so a blob getter can return an owned copy. */
typedef struct value {
    struct _duckdb_value handle;
    struct value *children;
    idx_t count;
    bool null;
    duckdb_logical_type type;
    ib_string bytes;
    union {
        i128 integer;
        double real;
        duckdb_uhugeint uhuge;
        duckdb_decimal decimal;
        duckdb_date date;
        duckdb_time time;
        duckdb_time_ns time_ns;
        duckdb_time_tz time_tz;
        duckdb_timestamp timestamp;
        duckdb_timestamp_s timestamp_s;
        duckdb_timestamp_ms timestamp_ms;
        duckdb_timestamp_ns timestamp_ns;
        duckdb_interval interval;
    };
} value;

static value *payload(duckdb_value v) { return v ? v->internal_ptr : NULL; }
duckdb_logical_type ib_duck_value_type(duckdb_value v) { return payload(v) ? payload(v)->type : NULL; }
static duckdb_type value_id(duckdb_value v) {
    return payload(v) && payload(v)->null ? DUCKDB_TYPE_SQLNULL : ib_duck_type_id(ib_duck_value_type(v));
}

static value *new_value(duckdb_logical_type owned) {
    if (!owned) return NULL;
    value *v = allocate(sizeof(value));
    if (!v) {
        ib_duck_destroy_type(&owned);
        return NULL;
    }
    v->handle.internal_ptr = v;
    v->type = owned;
    return v;
}

/* Only the root owns the logical type tree. Children borrow their member
   type, including typed NULLs, and are stored inline in the parent array. */
static void clear_payload(value *v) {
    for (idx_t i = 0; i < v->count; i++) clear_payload(&v->children[i]);
    free(v->children);
    free((void *)v->bytes.data);
}

void ib_duck_destroy_value(duckdb_value *handle) {
    if (!handle || !*handle) return;
    value *v = payload(*handle);
    *handle = NULL;
    clear_payload(v);
    ib_duck_destroy_type(&v->type);
    free(v);
}

bool ib_duck_is_null(duckdb_value v) { return value_id(v) == DUCKDB_TYPE_SQLNULL; }

static duckdb_value null_value(void) {
    value *v = new_value(ib_duck_type(DUCKDB_TYPE_SQLNULL));
    return v ? &v->handle : NULL;
}

idx_t ib_duck_children(duckdb_value v) { return payload(v) ? payload(v)->count : 0; }

duckdb_value ib_duck_child(duckdb_value v, idx_t i) {
    return i < ib_duck_children(v) ? &payload(v)->children[i].handle : NULL;
}

static bool add_children(value *v, idx_t count) {
    if (!count) return true;
    idx_t members = ib_duck_members(v->type);
    if (!members || count > SIZE_MAX / sizeof(value)) return false;
    v->children = allocate(count * sizeof(value));
    if (!v->children) return false;
    v->count = count;
    for (idx_t i = 0; i < count; i++) {
        value *child = &v->children[i];
        child->handle.internal_ptr = child;
        child->type = ib_duck_member(v->type, i % members);
    }
    return true;
}

static bool cast_child(value *dst, duckdb_value handle);

static bool copy_payload(value *dst, duckdb_value handle) {
    value *src = payload(handle);
    if (!src) return false;
    if (ib_duck_is_null(handle)) {
        dst->null = true;
        return true;
    }
    if (!ib_duck_equal(dst->type, src->type)) return cast_child(dst, handle);
    duckdb_logical_type type = dst->type;
    *dst = *src;
    dst->type = type;
    dst->handle.internal_ptr = dst;
    dst->children = NULL;
    dst->count = 0;
    if (src->bytes.data) {
        dst->bytes.data = copy_bytes(src->bytes.data, src->bytes.size);
        if (!dst->bytes.data) return false;
        dst->bytes.size = src->bytes.size;
    }

    if (!add_children(dst, src->count)) return false;
    for (idx_t i = 0; i < src->count; i++) {
        if (!copy_payload(&dst->children[i], &src->children[i].handle)) return false;
    }
    return true;
}

/* Sort pointers to the converted keys so duplicate detection neither changes
   entry order nor depends on the source representation. */
static i128 interval_key(duckdb_interval x) {
    return ((i128)x.months * 30 + x.days) * INT64_C(86400000000) + x.micros;
}

static int compare_key(const value *a, const value *b) {
    if (a->null || b->null) return a->null - b->null;
#define CMP(x, y) (((x) > (y)) - ((x) < (y)))
    switch (ib_duck_type_id(a->type)) {
    case DUCKDB_TYPE_STRUCT: case DUCKDB_TYPE_ARRAY: case DUCKDB_TYPE_LIST: case DUCKDB_TYPE_MAP:
        for (idx_t i = 0; i < a->count && i < b->count; ++i) {
            int cmp = compare_key(&a->children[i], &b->children[i]);
            if (cmp) return cmp;
        }
        return CMP(a->count, b->count);
    case DUCKDB_TYPE_VARCHAR: case DUCKDB_TYPE_BLOB: {
        size_t n = a->bytes.size < b->bytes.size ? a->bytes.size : b->bytes.size;
        int cmp = n ? memcmp(a->bytes.data, b->bytes.data, n) : 0;
        return cmp ? cmp : CMP(a->bytes.size, b->bytes.size);
    }
    case DUCKDB_TYPE_FLOAT: case DUCKDB_TYPE_DOUBLE:
        if (isnan(a->real) || isnan(b->real)) return !!isnan(a->real) - !!isnan(b->real);
        return CMP(a->real, b->real);
    case DUCKDB_TYPE_INTERVAL: return CMP(interval_key(a->interval), interval_key(b->interval));
    case DUCKDB_TYPE_UUID: case DUCKDB_TYPE_UHUGEINT:
        if (a->uhuge.upper != b->uhuge.upper) return CMP(a->uhuge.upper, b->uhuge.upper);
        return CMP(a->uhuge.lower, b->uhuge.lower);
    case DUCKDB_TYPE_DECIMAL: return CMP(unpack(a->decimal.value), unpack(b->decimal.value));
    case DUCKDB_TYPE_DATE: return CMP(a->date.days, b->date.days);
    case DUCKDB_TYPE_TIME: return CMP(a->time.micros, b->time.micros);
    case DUCKDB_TYPE_TIME_TZ: return CMP(a->time_tz.bits, b->time_tz.bits);
    case DUCKDB_TYPE_TIME_NS: return CMP(a->time_ns.nanos, b->time_ns.nanos);
    case DUCKDB_TYPE_TIMESTAMP_S: return CMP(a->timestamp_s.seconds, b->timestamp_s.seconds);
    case DUCKDB_TYPE_TIMESTAMP_MS: return CMP(a->timestamp_ms.millis, b->timestamp_ms.millis);
    case DUCKDB_TYPE_TIMESTAMP: case DUCKDB_TYPE_TIMESTAMP_TZ:
        return CMP(a->timestamp.micros, b->timestamp.micros);
    case DUCKDB_TYPE_TIMESTAMP_NS: case DUCKDB_TYPE_TIMESTAMP_TZ_NS:
        return CMP(a->timestamp_ns.nanos, b->timestamp_ns.nanos);
    default: return CMP(a->integer, b->integer);
    }
#undef CMP
}

static int compare_key_ptr(const void *a, const void *b) {
    return compare_key(*(const value *const *)a, *(const value *const *)b);
}

static bool unique_keys(const value *v, idx_t count) {
    if (count < 2) return true;
    const value **keys = allocate(count * sizeof(*keys));
    if (!keys) return false;
    for (idx_t i = 0; i < count; i++) keys[i] = &v->children[2 * i];
    qsort(keys, count, sizeof(*keys), compare_key_ptr);
    idx_t i = 1;
    while (i < count && compare_key(keys[i - 1], keys[i])) i++;
    free(keys);
    return i == count;
}

static duckdb_value nested_value(duckdb_logical_type owned, duckdb_value *values, duckdb_value *keys, idx_t count) {
    value *v = new_value(owned);
    if (!v) return NULL;
    duckdb_value result = &v->handle;
    bool map = value_id(result) == DUCKDB_TYPE_MAP;
    if (count && (!values || (map && (!keys || count > SIZE_MAX / 2)))) goto fail;
    if (!add_children(v, map ? count * 2 : count)) goto fail;
    for (idx_t i = 0; i < count; i++) {
        if (map && (ib_duck_is_null(keys[i]) || !copy_payload(&v->children[2 * i], keys[i]))) goto fail;
        if (!copy_payload(&v->children[map ? 2 * i + 1 : i], values[i])) goto fail;
    }
    if (map && !unique_keys(v, count)) goto fail;
    return result;
fail:
    ib_duck_destroy_value(&result);
    return NULL;
}

static duckdb_value create_list_value(duckdb_logical_type child, duckdb_value *values, idx_t count) {
    return nested_value(list_type(child), values, NULL, count);
}

static duckdb_value create_array_value(duckdb_logical_type child, duckdb_value *values, idx_t count) {
    return nested_value(array_type(child, count), values, NULL, count);
}

static duckdb_value create_struct_value(duckdb_logical_type type, duckdb_value *values) {
    if (ib_duck_type_id(type) != DUCKDB_TYPE_STRUCT) return NULL;
    return nested_value(ib_duck_clone_type(type), values, NULL, struct_count(type));
}

static duckdb_value create_map_value(duckdb_logical_type type, duckdb_value *keys, duckdb_value *values, idx_t count) {
    if (ib_duck_type_id(type) != DUCKDB_TYPE_MAP) return NULL;
    return nested_value(ib_duck_clone_type(type), values, keys, count);
}

duckdb_value ib_duck_cast_value(duckdb_value src, duckdb_logical_type type) {
    if (!src) return NULL;
    value *v = new_value(ib_duck_clone_type(type));
    if (!v) return NULL;
    duckdb_value result = &v->handle;
    if (!copy_payload(v, src)) ib_duck_destroy_value(&result);
    return result;
}

duckdb_value ib_duck_clone_value(duckdb_value src) {
    return ib_duck_cast_value(src, ib_duck_value_type(src));
}

static duckdb_value get_child(duckdb_value parent, duckdb_type id, idx_t i) {
    return value_id(parent) == id ? ib_duck_clone_value(ib_duck_child(parent, i)) : NULL;
}

static idx_t get_list_size(duckdb_value v) { return value_id(v) == DUCKDB_TYPE_LIST ? ib_duck_children(v) : 0; }
static idx_t get_map_size(duckdb_value v) { return value_id(v) == DUCKDB_TYPE_MAP ? ib_duck_children(v) / 2 : 0; }
static duckdb_value get_list_child(duckdb_value v, idx_t i) { return get_child(v, DUCKDB_TYPE_LIST, i); }
static duckdb_value get_struct_child(duckdb_value v, idx_t i) { return get_child(v, DUCKDB_TYPE_STRUCT, i); }
static duckdb_value get_map_key(duckdb_value v, idx_t i) {
    return i < get_map_size(v) ? get_child(v, DUCKDB_TYPE_MAP, i * 2) : NULL;
}
static duckdb_value get_map_value(duckdb_value v, idx_t i) {
    return i < get_map_size(v) ? get_child(v, DUCKDB_TYPE_MAP, i * 2 + 1) : NULL;
}

static duckdb_value bytes_value(duckdb_type id, const void *src, idx_t n) {
    if (n > UINT32_MAX || (!src && n)) return NULL;
    char *copy = copy_bytes(src, n);
    if (!copy) return NULL;
    value *v = new_value(ib_duck_type(id));
    if (!v) {
        free(copy);
        return NULL;
    }
    v->bytes = (ib_string){copy, n};
    return &v->handle;
}

static duckdb_value varchar_length(const char *s, idx_t n) {
    if (!s || n > UINT32_MAX || !ib_duck_utf8(s, n)) return NULL;
    return bytes_value(DUCKDB_TYPE_VARCHAR, s, n);
}

static duckdb_value varchar_value(const char *s) { return s ? varchar_length(s, strlen(s)) : NULL; }
static duckdb_value blob_value(const uint8_t *src, idx_t n) { return bytes_value(DUCKDB_TYPE_BLOB, src, n); }

static int hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static duckdb_blob get_blob(duckdb_value handle) {
    duckdb_type id = value_id(handle);
    if (!handle || id == DUCKDB_TYPE_SQLNULL) return (duckdb_blob){0};
    if (id != DUCKDB_TYPE_BLOB && id != DUCKDB_TYPE_VARCHAR) {
        ib_duck_error("unsupported DuckDB value conversion to BLOB");
        return (duckdb_blob){0};
    }
    ib_string bytes = payload(handle)->bytes;
    char *copy = copy_bytes(bytes.data, bytes.size);
    if (!copy) return (duckdb_blob){0};
    if (id == DUCKDB_TYPE_BLOB) return (duckdb_blob){copy, bytes.size};
    idx_t used = 0;
    for (idx_t i = 0; i < bytes.size; i++) {
        unsigned char c = (unsigned char)copy[i];
        if (c > 127) goto invalid;
        if (c == '\\') {
            if (bytes.size - i < 4 || copy[i + 1] != 'x') goto invalid;
            int hi = hex_digit(copy[i + 2]), lo = hex_digit(copy[i + 3]);
            if (hi < 0 || lo < 0) goto invalid;
            c = (unsigned char)(16 * hi + lo);
            i += 3;
        }
        copy[used++] = (char)c;
    }
    return (duckdb_blob){copy, used};
invalid:
    free(copy);
    ib_duck_error("invalid VARCHAR to BLOB conversion, expected ASCII or \\xHH");
    return (duckdb_blob){0};
}

static char *format_blob(ib_string bytes) {
    const char *hex = "0123456789ABCDEF";
    if (bytes.size > (SIZE_MAX - 1) / 4) return NULL;
    char *out = allocate(4 * bytes.size + 1);
    if (!out) return NULL;
    char *p = out;
    for (idx_t i = 0; i < bytes.size; i++) {
        unsigned char c = (unsigned char)bytes.data[i];
        if (c < 32 || c > 126 || c == '\\' || c == '\'' || c == '"') {
            *p++ = '\\';
            *p++ = 'x';
            *p++ = hex[c / 16];
            *p++ = hex[c % 16];
        } else *p++ = (char)c;
    }
    return out;
}

static duckdb_value create_decimal(duckdb_decimal x) {
    value *v = new_value(decimal_type(x.width, x.scale));
    if (!v) return NULL;
    v->decimal = x;
    return &v->handle;
}

static duckdb_decimal get_decimal(duckdb_value v) {
    return value_id(v) == DUCKDB_TYPE_DECIMAL ? payload(v)->decimal : (duckdb_decimal){0};
}

#define FIXED_VALUES(X) \
    X(uhugeint, UHUGEINT, duckdb_uhugeint, uhuge) \
    X(uuid, UUID, duckdb_uhugeint, uhuge) \
    X(date, DATE, duckdb_date, date) \
    X(time, TIME, duckdb_time, time) \
    X(time_ns, TIME_NS, duckdb_time_ns, time_ns) \
    X(timestamp, TIMESTAMP, duckdb_timestamp, timestamp) \
    X(timestamp_tz, TIMESTAMP_TZ, duckdb_timestamp, timestamp) \
    X(timestamp_tz_ns, TIMESTAMP_TZ_NS, duckdb_timestamp_ns, timestamp_ns) \
    X(timestamp_s, TIMESTAMP_S, duckdb_timestamp_s, timestamp_s) \
    X(timestamp_ms, TIMESTAMP_MS, duckdb_timestamp_ms, timestamp_ms) \
    X(timestamp_ns, TIMESTAMP_NS, duckdb_timestamp_ns, timestamp_ns) \
    X(interval, INTERVAL, duckdb_interval, interval)

#define FIXED(name, id, ctype, field) \
    static duckdb_value create_##name(ctype x) { \
        value *v = new_value(ib_duck_type(DUCKDB_TYPE_##id)); \
        if (!v) return NULL; \
        v->field = x; \
        return &v->handle; \
    } \
    static ctype get_##name(duckdb_value v) { \
        if (value_id(v) == DUCKDB_TYPE_##id) return payload(v)->field; \
        if (v && !ib_duck_is_null(v)) ib_duck_error("unsupported DuckDB value conversion to " #id); \
        return (ctype){0}; \
    }
FIXED_VALUES(FIXED)
FIXED(time_tz, TIME_TZ, duckdb_time_tz, time_tz)
#undef FIXED

static duckdb_value make_integer(duckdb_type id, i128 x) {
    value *v = new_value(ib_duck_type(id));
    if (!v) return NULL;
    v->integer = x;
    return &v->handle;
}

/* Parse integers in decimal digits. Routing UINT64_MAX through double
   would round it up to 2^64. One guard digit suffices for decimal rounding. */
static bool parse_integer(ib_string bytes, unsigned scale, bool allow_base, i128 *result) {
    const char *s = bytes.data;
    if (memchr(s, 0, bytes.size)) return false;
    while (isspace((unsigned char)*s)) s++;
    bool negative = *s == '-';
    unsigned base = 10;
    if (allow_base && !negative && *s == '0') {
        if (s[1] == 'x' || s[1] == 'X') base = 16;
        if (s[1] == 'b' || s[1] == 'B') base = 2;
    }
    if (base != 10) s += 2;
    else if (negative || *s == '+') s++;

    unsigned char digits[128] = {0};
    int64_t n = 0, fractional = 0, exponent = 0;
    bool point = false, any = false, prev_digit = false;
    while (*s) {
        int digit = hex_digit(*s);
        if (digit >= 0 && (unsigned)digit < base) {
            if (n || digit) {
                if (n < 128) digits[n] = (unsigned char)digit;
                n++;
            }
            fractional += point;
            any = prev_digit = true;
        } else if (base == 10 && !point && *s == '.') {
            point = true;
            prev_digit = false;
        } else if (*s == '_' && prev_digit && (unsigned)hex_digit(s[1]) < base) {
            prev_digit = false;
        } else break;
        s++;
    }
    if (!any) return false;
    if (base == 10 && (*s == 'e' || *s == 'E')) {
        s++;
        bool minus = *s == '-';
        if (*s == '+' || minus) s++;
        if (!isdigit((unsigned char)*s)) return false;
        while (isdigit((unsigned char)*s)) {
            if (exponent > UINT32_MAX) return false;
            exponent = exponent * 10 + *s++ - '0';
        }
        if (minus) exponent = -exponent;
    }
    while (isspace((unsigned char)*s)) s++;
    if (*s) return false;
    int64_t places = n ? n + exponent + scale - fractional : 0;
    if (places > 127) return false;
    u128 limit = ((u128)1 << 127) - !negative, magnitude = 0;
    for (int64_t i = 0; i < places; i++) {
        if (magnitude > (limit - digits[i]) / base) return false;
        magnitude = magnitude * base + digits[i];
    }
    if (places >= 0 && places < n && digits[places] >= 5) magnitude++;
    if (magnitude > limit) return false;
    *result = negative ? (i128)-magnitude : (i128)magnitude;
    return true;
}

static bool get_integer(duckdb_value v, i128 *out) {
    duckdb_type id = value_id(v);
    if ((id >= DUCKDB_TYPE_BOOLEAN && id <= DUCKDB_TYPE_UBIGINT) || id == DUCKDB_TYPE_HUGEINT) {
        *out = payload(v)->integer;
        return true;
    }
    if (id == DUCKDB_TYPE_VARCHAR) return parse_integer(payload(v)->bytes, 0, true, out);
    if (id == DUCKDB_TYPE_FLOAT || id == DUCKDB_TYPE_DOUBLE) {
        double x = nearbyint(payload(v)->real);
        if (!(x >= -0x1p127 && x < 0x1p127)) return false;
        *out = (i128)x;
        return true;
    }
    if (id == DUCKDB_TYPE_UHUGEINT) {
        duckdb_uhugeint u = payload(v)->uhuge;
        if (u.upper > INT64_MAX) return false;
        *out = ((i128)u.upper << 64) | u.lower;
        return true;
    }
    if (id == DUCKDB_TYPE_DECIMAL) {
        duckdb_decimal d = payload(v)->decimal;
        i128 x = unpack(d.value), divisor = power10(d.scale);
        *out = x / divisor;
        if (d.scale && x % divisor >= divisor / 2) (*out)++;
        if (d.scale && x % divisor <= -divisor / 2) (*out)--;
        return true;
    }
    if (v && id != DUCKDB_TYPE_SQLNULL && id != DUCKDB_TYPE_BLOB)
        ib_duck_error("unsupported DuckDB value conversion to integer");
    return false;
}

#define INTEGERS(X) \
    X(int8, TINYINT, int8_t, INT8_MIN, INT8_MAX) \
    X(int16, SMALLINT, int16_t, INT16_MIN, INT16_MAX) \
    X(int32, INTEGER, int32_t, INT32_MIN, INT32_MAX) \
    X(int64, BIGINT, int64_t, INT64_MIN, INT64_MAX) \
    X(uint8, UTINYINT, uint8_t, 0, UINT8_MAX) \
    X(uint16, USMALLINT, uint16_t, 0, UINT16_MAX) \
    X(uint32, UINTEGER, uint32_t, 0, UINT32_MAX) \
    X(uint64, UBIGINT, uint64_t, 0, UINT64_MAX)

#define INTEGER(name, id, ctype, lo, hi) \
    static duckdb_value create_##name(ctype x) { return make_integer(DUCKDB_TYPE_##id, x); } \
    static ctype get_##name(duckdb_value v) { \
        i128 x; \
        if (get_integer(v, &x) && x >= (i128)(lo) && x <= (i128)(hi)) return (ctype)x; \
        return (ctype)(lo); \
    }
INTEGERS(INTEGER)
#undef INTEGER

static duckdb_value create_bool(bool x) { return make_integer(DUCKDB_TYPE_BOOLEAN, x); }
static duckdb_value create_hugeint(duckdb_hugeint x) { return make_integer(DUCKDB_TYPE_HUGEINT, unpack(x)); }
static duckdb_hugeint get_hugeint(duckdb_value v) {
    i128 x;
    return get_integer(v, &x) ? pack(x) : (duckdb_hugeint){0, INT64_MIN};
}

static duckdb_value make_real(duckdb_type id, double x) {
    value *v = new_value(ib_duck_type(id));
    if (!v) return NULL;
    v->real = x;
    return &v->handle;
}

static duckdb_value create_double(double x) { return make_real(DUCKDB_TYPE_DOUBLE, x); }
static duckdb_value create_float(float x) { return make_real(DUCKDB_TYPE_FLOAT, x); }

static double parse_real_text(const char *s, bool single, bool *valid) {
    while (isspace((unsigned char)*s)) s++;
    const char *unsigned_part = s + (*s == '+' || *s == '-');
    if (*unsigned_part == '0' && (unsigned_part[1] == 'x' || unsigned_part[1] == 'X')) return NAN;
    char *end;
    errno = 0;
    double result = single ? strtof(s, &end) : strtod(s, &end);
    if (end == s || (errno == ERANGE && (isinf(result) || result == 0))) return NAN;
    while (isspace((unsigned char)*end)) end++;
    if (valid) *valid = !*end;
    return *end ? NAN : result;
}

static double parse_real(ib_string bytes, bool single, bool *valid) {
    if (valid) *valid = false;
    const char *s = bytes.data;
    if (memchr(s, 0, bytes.size)) return NAN;
    if (!strchr(s, '_')) return parse_real_text(s, single, valid);
    char *digits = allocate(bytes.size + 1);
    if (!digits) return NAN;
    char *p = digits;
    for (idx_t i = 0; i < bytes.size; i++) {
        if (s[i] != '_') *p++ = s[i];
        else if (!i || !isdigit((unsigned char)s[i - 1]) || !isdigit((unsigned char)s[i + 1])) {
            free(digits);
            return NAN;
        }
    }
    double result = parse_real_text(digits, single, valid);
    free(digits);
    return result;
}

static double get_double(duckdb_value v) {
    switch (value_id(v)) {
    case DUCKDB_TYPE_FLOAT: case DUCKDB_TYPE_DOUBLE: return payload(v)->real;
    case DUCKDB_TYPE_DECIMAL: return decimal_to_double(payload(v)->decimal);
    case DUCKDB_TYPE_UHUGEINT: return uhuge_to_double(payload(v)->uhuge);
    case DUCKDB_TYPE_VARCHAR: return parse_real(payload(v)->bytes, false, NULL);
    default: {
        i128 x;
        return get_integer(v, &x) ? (double)x : NAN;
    }
    }
}

static bool get_bool(duckdb_value v) {
    if (!v || ib_duck_is_null(v) || value_id(v) == DUCKDB_TYPE_BLOB) return false;
    if (value_id(v) == DUCKDB_TYPE_VARCHAR) {
        ib_string s = payload(v)->bytes;
        return (s.size == 1 && strchr("YyTt1", *s.data) && *s.data) ||
               (s.size == 3 && !strncasecmp(s.data, "yes", 3)) ||
               (s.size == 4 && !strncasecmp(s.data, "true", 4));
    }
    return get_double(v) != 0;
}

static float get_float(duckdb_value v) {
    if (value_id(v) == DUCKDB_TYPE_VARCHAR) return (float)parse_real(payload(v)->bytes, true, NULL);
    duckdb_type id = value_id(v);
    if ((id >= DUCKDB_TYPE_BOOLEAN && id <= DUCKDB_TYPE_UBIGINT) || id == DUCKDB_TYPE_HUGEINT)
        return (float)payload(v)->integer;
    double x = get_double(v);
    float converted = (float)x;
    return isfinite(x) && !isfinite(converted) ? NAN : converted;
}

bool ib_duck_read_value(duckdb_value v, duckdb_type expected, void *out) {
    if (!out || !v || value_id(v) != expected) return false;
    switch (expected) {
#define STORE(name, id, ctype, lo, hi) \
    case DUCKDB_TYPE_##id: { ctype x = get_##name(v); memcpy(out, &x, sizeof(x)); return true; }
    INTEGERS(STORE)
    STORE(bool, BOOLEAN, bool, 0, 0)
    STORE(float, FLOAT, float, 0, 0)
    STORE(double, DOUBLE, double, 0, 0)
    STORE(date, DATE, duckdb_date, 0, 0)
    STORE(time, TIME, duckdb_time, 0, 0)
    STORE(timestamp, TIMESTAMP, duckdb_timestamp, 0, 0)
    STORE(timestamp_tz, TIMESTAMP_TZ, duckdb_timestamp, 0, 0)
    STORE(timestamp_s, TIMESTAMP_S, duckdb_timestamp_s, 0, 0)
    STORE(timestamp_ms, TIMESTAMP_MS, duckdb_timestamp_ms, 0, 0)
    STORE(timestamp_ns, TIMESTAMP_NS, duckdb_timestamp_ns, 0, 0)
    STORE(timestamp_tz_ns, TIMESTAMP_TZ_NS, duckdb_timestamp_ns, 0, 0)
    STORE(hugeint, HUGEINT, duckdb_hugeint, 0, 0)
    STORE(uhugeint, UHUGEINT, duckdb_uhugeint, 0, 0)
    STORE(interval, INTERVAL, duckdb_interval, 0, 0)
#undef STORE
    case DUCKDB_TYPE_UUID: {
        duckdb_uhugeint uuid = get_uuid(v);
        uuid.upper ^= UINT64_C(1) << 63;
        memcpy(out, &uuid, sizeof(uuid));
        return true;
    }
    case DUCKDB_TYPE_DECIMAL: {
        duckdb_decimal d = get_decimal(v);
        i128 x = unpack(d.value), limit = power10(d.width);
        if (x <= -limit || x >= limit) return false;
        switch (ib_duck_decimal_storage(ib_duck_value_type(v))) {
        case DUCKDB_TYPE_SMALLINT: memcpy(out, &(int16_t){(int16_t)x}, sizeof(int16_t)); break;
        case DUCKDB_TYPE_INTEGER: memcpy(out, &(int32_t){(int32_t)x}, sizeof(int32_t)); break;
        case DUCKDB_TYPE_BIGINT: memcpy(out, &(int64_t){(int64_t)x}, sizeof(int64_t)); break;
        case DUCKDB_TYPE_HUGEINT: memcpy(out, &d.value, sizeof(d.value)); break;
        default: return false;
        }
        return true;
    }
    case DUCKDB_TYPE_VARCHAR: case DUCKDB_TYPE_BLOB:
        memcpy(out, &payload(v)->bytes, sizeof(ib_string));
        return true;
    default: return false;
    }
}

/* A STRING or BLOB borrows the bytes of the input value until the
   parameter or appender makes its own copy. */
ib_parameter ib_duck_parameter(duckdb_value handle) {
    value *v = payload(handle);
    duckdb_type id = value_id(handle);
    ib_parameter p = {.tag = ib_duck_exact_leaf(id), .valid = 1};
    switch (id) {
    case DUCKDB_TYPE_SQLNULL: return (ib_parameter){.tag = IB_INTEGER};
    case DUCKDB_TYPE_VARCHAR: case DUCKDB_TYPE_BLOB: p.slot.bytes = v->bytes; break;
    case DUCKDB_TYPE_FLOAT: case DUCKDB_TYPE_DOUBLE: p.slot.real = v->real; break;
    case DUCKDB_TYPE_DATE: p.slot.number = v->date.days; break;
    case DUCKDB_TYPE_TIME: p.slot.number = v->time.micros; break;
    case DUCKDB_TYPE_TIMESTAMP_S: case DUCKDB_TYPE_TIMESTAMP_MS: {
        int64_t ticks = id == DUCKDB_TYPE_TIMESTAMP_S ? v->timestamp_s.seconds : v->timestamp_ms.millis;
        if (!ib_timestamp_micros(p.tag, ticks, &p.slot.number)) p.tag = 0;
        break;
    }
    case DUCKDB_TYPE_TIMESTAMP: case DUCKDB_TYPE_TIMESTAMP_TZ: p.slot.number = v->timestamp.micros; break;
    case DUCKDB_TYPE_TIMESTAMP_NS: case DUCKDB_TYPE_TIMESTAMP_TZ_NS: p.slot.number = v->timestamp_ns.nanos; break;
    case DUCKDB_TYPE_INTERVAL:
        p.slot.interval = (ib_interval){v->interval.micros, v->interval.days, v->interval.months};
        break;
    case DUCKDB_TYPE_HUGEINT:
        p.slot.wide = (ib_wide){(uint64_t)v->integer, (uint64_t)((u128)v->integer >> 64)};
        break;
    case DUCKDB_TYPE_UHUGEINT: p.slot.wide = (ib_wide){v->uhuge.lower, v->uhuge.upper}; break;
    case DUCKDB_TYPE_DECIMAL:
        p.tag = IB_DECIMAL(v->decimal.width, v->decimal.scale);
        p.slot.wide = (ib_wide){v->decimal.value.lower, (uint64_t)v->decimal.value.upper};
        break;
    default:
        if (id >= DUCKDB_TYPE_BOOLEAN && id <= DUCKDB_TYPE_UBIGINT) p.slot.bits = (uint64_t)v->integer;
        else p.tag = 0;
    }
    return p;
}

/* Bind getters return owned values. Preserve the declared type even when a
   SQL NULL uses no slot, or the carrier is wider than a legacy parameter. */
static bool bind_number(value *v, uint64_t lo, uint64_t hi) {
    int64_t x = (int64_t)lo;
    switch (ib_duck_type_id(v->type)) {
#define BIND_INT(name, id, ctype, lower, upper) \
    case DUCKDB_TYPE_##id: \
        v->integer = sizeof(ctype) == 8 && (lower) == 0 ? (i128)lo : (i128)x; \
        return v->integer >= (i128)(lower) && v->integer <= (i128)(upper);
    INTEGERS(BIND_INT)
#undef BIND_INT
    case DUCKDB_TYPE_BOOLEAN: v->integer = lo; return lo <= 1;
    case DUCKDB_TYPE_FLOAT:
    case DUCKDB_TYPE_DOUBLE:
        memcpy(&v->real, &lo, sizeof(lo));
        if (ib_duck_type_id(v->type) == DUCKDB_TYPE_FLOAT) {
            float f = (float)v->real;
            if (isfinite(v->real) && !isfinite(f)) return false;
            v->real = f;
        }
        return true;
    case DUCKDB_TYPE_DATE: v->date = (duckdb_date){(int32_t)x}; return x >= INT32_MIN && x <= INT32_MAX;
    case DUCKDB_TYPE_TIME: v->time = (duckdb_time){x}; return true;
    case DUCKDB_TYPE_TIMESTAMP_S:
        v->timestamp_s = (duckdb_timestamp_s){ib_timestamp_ticks(IB_TIMESTAMP_S, x)}; return true;
    case DUCKDB_TYPE_TIMESTAMP_MS:
        v->timestamp_ms = (duckdb_timestamp_ms){ib_timestamp_ticks(IB_TIMESTAMP_MS, x)}; return true;
    case DUCKDB_TYPE_TIMESTAMP: case DUCKDB_TYPE_TIMESTAMP_TZ:
        v->timestamp = (duckdb_timestamp){x}; return true;
    case DUCKDB_TYPE_TIMESTAMP_NS: case DUCKDB_TYPE_TIMESTAMP_TZ_NS:
        v->timestamp_ns = (duckdb_timestamp_ns){x}; return true;
    case DUCKDB_TYPE_HUGEINT: v->integer = unpack((duckdb_hugeint){lo, (int64_t)hi}); return true;
    case DUCKDB_TYPE_UHUGEINT: v->uhuge = (duckdb_uhugeint){lo, hi}; return true;
    case DUCKDB_TYPE_DECIMAL:
        v->decimal = (duckdb_decimal){decimal_width(v->type), decimal_scale(v->type), {lo, (int64_t)hi}};
        return true;
    default: return false;
    }
}

static bool bind_bytes(value *v, const char *data, size_t size) {
    if (ib_duck_type_id(v->type) == DUCKDB_TYPE_UUID) {
        if (size != 16 || !data) return false;
        u128 bits = 0;
        for (size_t i = 0; i < 16; i++) bits = (bits << 8) | (uint8_t)data[i];
        v->uhuge = (duckdb_uhugeint){(uint64_t)bits, (uint64_t)(bits >> 64)};
        return true;
    }
    v->bytes = (ib_string){copy_bytes(data, size), size};
    return v->bytes.data != NULL;
}

static bool bind_packed(value *v, ib_reader *r, size_t *left) {
    duckdb_type id = ib_duck_type_id(v->type);
    if (id == DUCKDB_TYPE_LIST || id == DUCKDB_TYPE_ARRAY || id == DUCKDB_TYPE_MAP || id == DUCKDB_TYPE_STRUCT) {
        uint32_t count = 1;
        if (id != DUCKDB_TYPE_STRUCT && !ib_read_u32(r, &count)) return false;
        if (id == DUCKDB_TYPE_ARRAY && count != ib_duck_array_size(v->type)) return false;
        idx_t n = count * ib_duck_members(v->type);
        if (n > r->size - r->at || n > *left / sizeof(value) || !add_children(v, n)) return false;
        *left -= n * sizeof(value);
        for (idx_t i = 0; i < n; i++) {
            uint8_t valid;
            if (!ib_read_u8(r, &valid) || valid > 1 || (!valid && id == DUCKDB_TYPE_MAP && !(i % 2))) return false;
            v->children[i].null = !valid;
            if (valid && !bind_packed(&v->children[i], r, left)) return false;
        }
        return true;
    }
    if (id == DUCKDB_TYPE_VARCHAR || id == DUCKDB_TYPE_BLOB || id == DUCKDB_TYPE_UUID) {
        uint32_t size;
        if (!ib_read_u32(r, &size) || size > r->size - r->at || size >= *left) return false;
        *left -= size + 1;
        const char *data = (const char *)r->data + r->at;
        r->at += size;
        return bind_bytes(v, data, size);
    }
    uint64_t lo, hi;
    if (!ib_read_u64(r, &lo)) return false;
    hi = lo >> 63 ? UINT64_MAX : 0;
    if (id == DUCKDB_TYPE_HUGEINT || id == DUCKDB_TYPE_UHUGEINT || id == DUCKDB_TYPE_UBIGINT ||
        id == DUCKDB_TYPE_INTERVAL || decimal_width(v->type) > 18) {
        if (!ib_read_u64(r, &hi)) return false;
        if (id == DUCKDB_TYPE_UHUGEINT) hi ^= UINT64_C(1) << 63;
        if (id == DUCKDB_TYPE_UBIGINT && hi) return false;
        if (id == DUCKDB_TYPE_INTERVAL) {
            /* Undo the sign extension of the low and middle terms. */
            hi += lo >> 63;
            int32_t days = (int32_t)hi;
            int32_t months = (int32_t)((hi >> 32) + (days < 0));
            v->interval = (duckdb_interval){months, days, (int64_t)lo};
            return true;
        }
    }
    return bind_number(v, lo, hi);
}

static bool bind_slot(value *v, const ib_vector *arg) {
    if (!*arg->valid) {
        v->null = true;
        return true;
    }
    if (!arg->data) return false;
    if (arg->type >= IB_NESTED(0)) {
        ib_string bytes = *(const ib_string *)arg->data;
        size_t left = 512u << 20;
        if (!bytes.data || bytes.size > left) return false;
        ib_reader r = {(const uint8_t *)bytes.data, bytes.size, 0};
        return bind_packed(v, &r, &left) && r.at == r.size;
    }
    if (arg->type == IB_VARCHAR || arg->type == IB_JSON || arg->type == IB_BLOB || arg->type == IB_UUID) {
        ib_string bytes = *(const ib_string *)arg->data;
        return bind_bytes(v, bytes.data, bytes.size);
    }
    if (arg->type == IB_INTERVAL) {
        ib_interval x = *(const ib_interval *)arg->data;
        v->interval = (duckdb_interval){x.months, x.days, x.micros};
        return true;
    }
    ib_wide x = {0};
    bool wide = arg->type == IB_HUGEINT || arg->type == IB_UHUGEINT || (arg->type >> 16) == 1;
    memcpy(&x, arg->data, wide ? sizeof(x) : sizeof(x.lo));
    return bind_number(v, x.lo, x.hi);
}

static duckdb_value read_slot(duckdb_logical_type type, const ib_vector *arg) {
    value *v = new_value(type);
    if (!v) return NULL;
    duckdb_value result = &v->handle;
    if (!bind_slot(v, arg)) {
        ib_duck_error("invalid or out-of-range DuckDB function argument");
        ib_duck_destroy_value(&result);
    }
    return result;
}

duckdb_value ib_duck_value(const ib_registry *registry, const ib_vector *arg, duckdb_type expected) {
    if (!arg || !arg->valid) return NULL;
    uint64_t carrier = ib_duck_exact_leaf(expected);
    if (carrier && carrier != arg->type && ib_duck_map(expected) != arg->type) return NULL;
    duckdb_logical_type type = carrier ? ib_duck_type(expected) : ib_duck_logical(registry, arg->type);
    if (!type || ib_duck_type_id(type) != expected) {
        ib_duck_destroy_type(&type);
        return NULL;
    }
    return read_slot(type, arg);
}

/* The frozen signature carries aliases and physical widths. ANY instead
   takes its concrete logical type from the host's per-call shape table. */
duckdb_logical_type ib_duck_argument(const ib_call *call, idx_t index) {
    ib_duck_function *fn = call->user;
    idx_t slot = index;
    if (slot >= fn->desc.argc && (fn->desc.flags & IB_VARIADIC)) slot = fn->desc.argc - 1;
    if (slot >= fn->desc.argc || index >= call->argc) return NULL;
    uint64_t tag = call->args[index].type;
    if (!ib_any_parameter(fn->desc.args[slot]))
        return fn->desc.args[slot] == tag ? ib_duck_retain_type(fn->args[slot]) : NULL;
    const ib_registry *r = fn->registry;
    if (tag < IB_NESTED(0) + r->count) return ib_duck_logical(r, tag);
    const ib_call_with_types *frame = (const ib_call_with_types *)call;
    if (!frame->types || frame->type_count > 1024 - r->count) return NULL;
    ib_nested_type types[1024];
    memcpy(types, r->types, r->count * sizeof(*types));
    memcpy(types + r->count, frame->types, frame->type_count * sizeof(*types));
    return logical_from(types, r->count + frame->type_count, tag, 0);
}

duckdb_value ib_duck_bound_value(const ib_call *call, idx_t index, bool constant) {
    duckdb_logical_type type = ib_duck_argument(call, index);
    if (!type) return NULL;
    ib_vector arg = call->args[index];
    uint8_t absent = 0;
    if (!constant) arg.valid = &absent;
    return read_slot(type, &arg);
}

static char *format_integer(u128 magnitude, bool negative, unsigned scale) {
    char buffer[48];
    char *end = buffer + sizeof(buffer), *p = end;
    unsigned digits = 0;
    do {
        if (scale && digits == scale) *--p = '.';
        *--p = (char)('0' + magnitude % 10);
        magnitude /= 10;
        digits++;
    } while (magnitude || digits <= scale);
    if (negative) *--p = '-';
    return copy_bytes(p, (size_t)(end - p));
}

/* Find the fewest significant digits that round-trip at the source width,
   then use DuckDB's fixed-point range and its .0 suffix for whole values. */
static char *format_real(double x, bool single) {
    if (isnan(x)) return copy_bytes("nan", 3);
    if (isinf(x)) return signbit(x) ? copy_bytes("-inf", 4) : copy_bytes("inf", 3);
    char scientific[48], fixed[48];
    int max = single ? FLT_DECIMAL_DIG : DBL_DECIMAL_DIG;
    for (int precision = 0; precision < max; precision++) {
        int len = snprintf(scientific, sizeof(scientific), "%.*e", precision, x);
        if (len <= 0 || (size_t)len >= sizeof(scientific)) return NULL;
        double rounded = single ? strtof(scientific, NULL) : strtod(scientific, NULL);
        if (rounded != x) continue;
        char *exp = strchr(scientific, 'e');
        if (!exp) return NULL;
        int exponent = atoi(exp + 1);
        if (exponent < -4 || exponent >= 16) return copy_bytes(scientific, (size_t)len);
        int decimals = precision - exponent;
        if (decimals < 1) {
            /* With a positive exponent, rounding the binary value again
               could reintroduce low digits that were just discarded. */
            char *p = fixed;
            for (char *c = scientific; c < exp; c++) if (*c != '.') *p++ = *c;
            for (int i = decimals; i < 0; i++) *p++ = '0';
            *p++ = '.';
            *p++ = '0';
            return copy_bytes(fixed, (size_t)(p - fixed));
        }
        len = snprintf(fixed, sizeof(fixed), "%.*f", decimals, x);
        return len > 0 && (size_t)len < sizeof(fixed) ? copy_bytes(fixed, (size_t)len) : NULL;
    }
    return NULL;
}

static char *get_varchar(duckdb_value handle) {
    value *v = payload(handle);
    duckdb_type id = value_id(handle);
    if (!handle || ib_duck_is_null(handle)) return NULL;
    if (id == DUCKDB_TYPE_VARCHAR) return copy_bytes(v->bytes.data, v->bytes.size);
    if (id == DUCKDB_TYPE_BOOLEAN) return v->integer ? copy_bytes("true", 4) : copy_bytes("false", 5);
    if (id == DUCKDB_TYPE_BLOB) return format_blob(v->bytes);
    if (id == DUCKDB_TYPE_FLOAT || id == DUCKDB_TYPE_DOUBLE)
        return format_real(v->real, id == DUCKDB_TYPE_FLOAT);
    if (id == DUCKDB_TYPE_UHUGEINT)
        return format_integer(((u128)v->uhuge.upper << 64) | v->uhuge.lower, false, 0);
    if ((id >= DUCKDB_TYPE_TINYINT && id <= DUCKDB_TYPE_UBIGINT) || id == DUCKDB_TYPE_HUGEINT ||
        id == DUCKDB_TYPE_DECIMAL) {
        i128 x = id == DUCKDB_TYPE_DECIMAL ? unpack(v->decimal.value) : v->integer;
        return format_integer(x < 0 ? -(u128)x : (u128)x, x < 0, decimal_scale(v->type));
    }
    ib_duck_error("unsupported DuckDB value conversion to VARCHAR");
    return NULL;
}

static bool cast_decimal(value *dst, duckdb_value src) {
    uint8_t width = decimal_width(dst->type), scale = decimal_scale(dst->type);
    duckdb_type id = value_id(src);
    if (id == DUCKDB_TYPE_FLOAT || id == DUCKDB_TYPE_DOUBLE) {
        dst->decimal = double_to_decimal(payload(src)->real, width, scale);
        return dst->decimal.width != 0;
    }
    i128 x;
    if (id == DUCKDB_TYPE_BOOLEAN) x = payload(src)->integer * power10(scale);
    else if (id == DUCKDB_TYPE_VARCHAR) {
        if (!parse_integer(payload(src)->bytes, scale, false, &x)) return false;
    } else {
        /* Format exact numeric sources before changing scale. Going through
           double would lose digits in DECIMAL(38, s) and 128-bit integers. */
        char *text = get_varchar(src);
        if (!text) return false;
        bool ok = parse_integer((ib_string){text, strlen(text)}, scale, false, &x);
        free(text);
        if (!ok) return false;
    }
    i128 limit = power10(width);
    if (x <= -limit || x >= limit) return false;
    dst->decimal = (duckdb_decimal){width, scale, pack(x)};
    return true;
}

/* A failed cast invalidates the constructor. Do not use the numeric getters'
   error sentinels as values: every integer bit pattern is a legal child. */
static bool cast_child(value *dst, duckdb_value src) {
    duckdb_type from = value_id(src), to = ib_duck_type_id(dst->type);
    if (info(dst->type)->alias || info(ib_duck_value_type(src))->alias) return false;
    bool numeric = (from >= DUCKDB_TYPE_BOOLEAN && from <= DUCKDB_TYPE_DOUBLE) ||
                   from == DUCKDB_TYPE_HUGEINT || from == DUCKDB_TYPE_UHUGEINT || from == DUCKDB_TYPE_DECIMAL;
    if (to == DUCKDB_TYPE_VARCHAR && (numeric || from == DUCKDB_TYPE_BLOB)) {
        char *text = get_varchar(src);
        if (!text) return false;
        dst->bytes = (ib_string){text, strlen(text)};
        return true;
    }
    if (!numeric && from != DUCKDB_TYPE_VARCHAR) return false;
    if (to == DUCKDB_TYPE_BOOLEAN) {
        dst->integer = get_bool(src);
        if (from != DUCKDB_TYPE_VARCHAR || dst->integer) return true;
        ib_string s = payload(src)->bytes;
        return (s.size == 1 && *s.data && strchr("NnFf0", *s.data)) ||
               (s.size == 2 && !strncasecmp(s.data, "no", 2)) ||
               (s.size == 5 && !strncasecmp(s.data, "false", 5));
    }
    if (to == DUCKDB_TYPE_DECIMAL) return cast_decimal(dst, src);
    if (to == DUCKDB_TYPE_FLOAT || to == DUCKDB_TYPE_DOUBLE) {
        bool single = to == DUCKDB_TYPE_FLOAT;
        if (from == DUCKDB_TYPE_VARCHAR) {
            bool valid;
            dst->real = parse_real(payload(src)->bytes, single, &valid);
            return valid;
        }
        dst->real = single ? get_float(src) : get_double(src);
        return !isnan(dst->real) || ((from == DUCKDB_TYPE_FLOAT || from == DUCKDB_TYPE_DOUBLE) &&
                                    isnan(payload(src)->real));
    }
    i128 x;
    if (!get_integer(src, &x)) return false;
    switch (to) {
#define CHECK_INT(name, id, ctype, lower, upper) \
    case DUCKDB_TYPE_##id: \
        if (x < (i128)(lower) || x > (i128)(upper)) return false; \
        dst->integer = x; \
        return true;
    INTEGERS(CHECK_INT)
#undef CHECK_INT
    case DUCKDB_TYPE_HUGEINT: dst->integer = x; return true;
    case DUCKDB_TYPE_UHUGEINT:
        if (x < 0) return false;
        dst->uhuge = (duckdb_uhugeint){(uint64_t)x, (uint64_t)(x >> 64)};
        return true;
    default: return false;
    }
}

/* The legacy result accessors use zero on NULL or failed casts. Check
   casts explicitly instead of interpreting getter sentinels as failures. */
bool ib_duck_query_value(duckdb_logical_type type, const ib_vector *column, idx_t row, duckdb_type to, void *out) {
    duckdb_type from = ib_duck_type_id(type);
    if (!column->valid[row] || column->type >= IB_NESTED(0)) return false;
    bool wide = from == DUCKDB_TYPE_VARCHAR || from == DUCKDB_TYPE_BLOB || from == DUCKDB_TYPE_UUID ||
                from == DUCKDB_TYPE_INTERVAL || from == DUCKDB_TYPE_DECIMAL ||
                from == DUCKDB_TYPE_HUGEINT || from == DUCKDB_TYPE_UHUGEINT;
    ib_vector slot = {column->type == IB_JSON ? IB_VARCHAR : column->type,
                      (char *)column->data + row * (wide ? 16 : 8), column->valid + row};
    value src = {.type = type};
    src.handle.internal_ptr = &src;
    if (!bind_slot(&src, &slot)) return false;
    bool ok = false;
    if (to == DUCKDB_TYPE_DECIMAL) {
        if (from == to) {
            *(duckdb_decimal *)out = src.decimal;
            ok = true;
        }
    } else if (to == DUCKDB_TYPE_BLOB || (from == DUCKDB_TYPE_VARCHAR && to == from)) {
        if (from == to) {
            if (to == DUCKDB_TYPE_BLOB) *(duckdb_blob *)out = (duckdb_blob){(void *)src.bytes.data, src.bytes.size};
            else *(duckdb_string *)out = (duckdb_string){(char *)src.bytes.data, src.bytes.size};
            src.bytes.data = NULL;
            ok = true;
        }
    } else if (to == DUCKDB_TYPE_TIMESTAMP && ib_coarse_timestamp(column->type)) {
        *(duckdb_timestamp *)out = (duckdb_timestamp){((const int64_t *)column->data)[row]};
        ok = true;
    } else if (to == DUCKDB_TYPE_TIMESTAMP &&
               (from == DUCKDB_TYPE_TIMESTAMP_TZ || from == DUCKDB_TYPE_TIMESTAMP_NS ||
                from == DUCKDB_TYPE_TIMESTAMP_TZ_NS)) {
        int64_t micros = from == DUCKDB_TYPE_TIMESTAMP_TZ ? src.timestamp.micros : src.timestamp_ns.nanos;
        if (from != DUCKDB_TYPE_TIMESTAMP_TZ && micros != -INT64_MAX && micros != INT64_MAX) micros /= 1000;
        *(duckdb_timestamp *)out = (duckdb_timestamp){micros};
        ok = true;
    } else if (from == to) {
        ok = ib_duck_read_value(&src.handle, to, out);
    } else {
        logical target = {.id = to};
        target.handle.internal_ptr = &target;
        value dst = {.type = &target.handle};
        dst.handle.internal_ptr = &dst;
        if (cast_child(&dst, &src.handle)) {
            if (to == DUCKDB_TYPE_VARCHAR) {
                *(duckdb_string *)out = (duckdb_string){(char *)dst.bytes.data, dst.bytes.size};
                ok = true;
            } else ok = ib_duck_read_value(&dst.handle, to, out);
        }
    }
    clear_payload(&src);
    return ok;
}

static char *sql_string(duckdb_value handle) {
    if (!handle) return NULL;
    duckdb_type id = value_id(handle);
    if (id == DUCKDB_TYPE_SQLNULL) return copy_bytes("NULL", 4);
    if (id == DUCKDB_TYPE_VARCHAR) {
        ib_string s = payload(handle)->bytes;
        if (s.size == 1 && !*s.data) return copy_bytes("chr(0)", 6);
        if (s.size > (SIZE_MAX - 3) / 2) return NULL;
        char *out = allocate(2 * s.size + 3);
        if (!out) return NULL;
        char *p = out;
        *p++ = '\'';
        for (idx_t i = 0; i < s.size; i++) {
            if (s.data[i] == '\'') *p++ = '\'';
            *p++ = s.data[i];
        }
        *p = '\'';
        return out;
    }
    const char *suffix = NULL;
    if (id == DUCKDB_TYPE_BLOB) suffix = "'::BLOB";
    if (id == DUCKDB_TYPE_FLOAT || id == DUCKDB_TYPE_DOUBLE) {
        double x = payload(handle)->real;
        if (id == DUCKDB_TYPE_DOUBLE && isinf(x))
            return x < 0 ? copy_bytes("-1e1000", 7) : copy_bytes("1e1000", 6);
        if (!isfinite(x) || (x == 0 && signbit(x))) suffix = id == DUCKDB_TYPE_FLOAT ? "'::FLOAT" : "'::DOUBLE";
    }
    char *text = get_varchar(handle);
    if (!text || !suffix) return text;
    size_t n = strlen(text);
    char *out = allocate(n + strlen(suffix) + 2);
    if (out) {
        out[0] = '\'';
        memcpy(out + 1, text, n);
        memcpy(out + 1 + n, suffix, strlen(suffix));
    }
    free(text);
    return out;
}

static duckdb_time to_time(duckdb_time_struct fields) {
    int64_t seconds = (fields.hour * 60 + fields.min) * 60 + fields.sec;
    return (duckdb_time){seconds * 1000000 + fields.micros};
}

void ib_duck_types_api(duckdb_ext_api_v1 *api) {
    api->duckdb_to_time = to_time;
    api->duckdb_create_logical_type = ib_duck_type;
    api->duckdb_get_type_id = ib_duck_type_id;
    api->duckdb_geometry_type_get_crs = geometry_crs;
    api->duckdb_destroy_logical_type = ib_duck_destroy_type;
    api->duckdb_logical_type_get_alias = ib_duck_alias;
    api->duckdb_logical_type_set_alias = ib_duck_set_alias;
    api->duckdb_create_list_type = list_type;
    api->duckdb_create_array_type = array_type;
    api->duckdb_create_map_type = map_type;
    api->duckdb_create_struct_type = struct_type;
    api->duckdb_create_union_type = union_type;
    api->duckdb_create_enum_type = enum_type;
    api->duckdb_create_decimal_type = decimal_type;
    api->duckdb_list_type_child_type = list_child;
    api->duckdb_array_type_child_type = array_child;
    api->duckdb_array_type_array_size = ib_duck_array_size;
    api->duckdb_map_type_key_type = map_key;
    api->duckdb_map_type_value_type = map_value;
    api->duckdb_struct_type_child_count = struct_count;
    api->duckdb_struct_type_child_name = struct_name;
    api->duckdb_struct_type_child_type = struct_child;
    api->duckdb_union_type_member_count = union_count;
    api->duckdb_union_type_member_name = union_name;
    api->duckdb_union_type_member_type = union_child;
    api->duckdb_enum_dictionary_size = enum_count;
    api->duckdb_enum_dictionary_value = enum_name;
    api->duckdb_enum_internal_type = enum_storage;
    api->duckdb_decimal_width = decimal_width;
    api->duckdb_decimal_scale = decimal_scale;
    api->duckdb_decimal_internal_type = ib_duck_decimal_storage;
    api->duckdb_hugeint_to_double = huge_to_double;
    api->duckdb_uhugeint_to_double = uhuge_to_double;
    api->duckdb_double_to_hugeint = double_to_huge;
    api->duckdb_double_to_uhugeint = double_to_uhuge;
    api->duckdb_decimal_to_double = decimal_to_double;
    api->duckdb_double_to_decimal = double_to_decimal;
    api->duckdb_create_varchar = varchar_value;
    api->duckdb_create_varchar_length = varchar_length;
    api->duckdb_get_varchar = get_varchar;
    api->duckdb_value_to_string = sql_string;
    api->duckdb_create_blob = blob_value;
    api->duckdb_get_blob = get_blob;
    api->duckdb_create_time_tz_value = create_time_tz;
    api->duckdb_get_time_tz = get_time_tz;
    api->duckdb_create_null_value = null_value;
    api->duckdb_create_list_value = create_list_value;
    api->duckdb_create_array_value = create_array_value;
    api->duckdb_create_struct_value = create_struct_value;
    api->duckdb_create_map_value = create_map_value;
    api->duckdb_get_list_size = get_list_size;
    api->duckdb_get_list_child = get_list_child;
    api->duckdb_get_struct_child = get_struct_child;
    api->duckdb_get_map_size = get_map_size;
    api->duckdb_get_map_key = get_map_key;
    api->duckdb_get_map_value = get_map_value;
    api->duckdb_is_null_value = ib_duck_is_null;
    api->duckdb_get_value_type = ib_duck_value_type;
    api->duckdb_destroy_value = ib_duck_destroy_value;
#define PAIR(name, ...) \
    api->duckdb_create_##name = create_##name; \
    api->duckdb_get_##name = get_##name;
    INTEGERS(PAIR)
    FIXED_VALUES(PAIR)
    PAIR(hugeint, 0)
    PAIR(decimal, 0)
    PAIR(float, 0)
    PAIR(double, 0)
    PAIR(bool, 0)
#undef PAIR
}
