#include "bridge.h"

#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Keep the declared DuckDB type for the physical vector layout. The native
   type is the carrier used by the binder and the column interchange. */
uint64_t ib_duck_map(duckdb_type type) {
    switch (type) {
    case DUCKDB_TYPE_BOOLEAN: return IB_BOOL;
    case DUCKDB_TYPE_TINYINT:
    case DUCKDB_TYPE_SMALLINT:
    case DUCKDB_TYPE_UTINYINT:
    case DUCKDB_TYPE_USMALLINT:
    case DUCKDB_TYPE_INTEGER: return IB_INTEGER;
    case DUCKDB_TYPE_UINTEGER:
    case DUCKDB_TYPE_BIGINT: return IB_BIGINT;
    case DUCKDB_TYPE_UBIGINT: return IB_UBIGINT;
    case DUCKDB_TYPE_FLOAT:
    case DUCKDB_TYPE_DOUBLE: return IB_DOUBLE;
    case DUCKDB_TYPE_VARCHAR: return IB_VARCHAR;
    case DUCKDB_TYPE_BLOB: return IB_BLOB;
    default: return 0;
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
    char *alias;
    idx_t size, count;
    uint8_t width, scale;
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

static void destroy_type(duckdb_logical_type *handle) {
    if (!handle || !*handle) return;
    logical *type = info(*handle);
    *handle = NULL;
    for (idx_t i = 0; i < type->count; i++) {
        destroy_type(&type->members[i].child);
        free(type->members[i].name);
    }
    free(type->alias);
    free(type);
}

char *ib_duck_alias(duckdb_logical_type handle) {
    const char *alias = info(handle) ? info(handle)->alias : NULL;
    return alias ? copy_bytes(alias, strlen(alias)) : NULL;
}

void ib_duck_set_alias(duckdb_logical_type handle, const char *alias) {
    logical *type = info(handle);
    if (!type) return;
    char *copy = alias && *alias ? copy_bytes(alias, strlen(alias)) : NULL;
    free(type->alias);
    type->alias = copy;
}

static duckdb_logical_type clone_type(duckdb_logical_type handle) {
    logical *src = info(handle);
    if (!src) return NULL;
    logical *dst = new_type(src->id, src->count);
    if (!dst) return NULL;
    duckdb_logical_type result = &dst->handle;
    dst->size = src->size;
    dst->width = src->width;
    dst->scale = src->scale;
    dst->alias = ib_duck_alias(handle);
    if (src->alias && !dst->alias) goto fail;
    for (idx_t i = 0; i < src->count; i++) {
        member m = src->members[i];
        if (m.name && !(dst->members[i].name = copy_bytes(m.name, strlen(m.name)))) goto fail;
        if (m.child && !(dst->members[i].child = clone_type(m.child))) goto fail;
    }
    return result;
fail:
    destroy_type(&result);
    return NULL;
}

static duckdb_logical_type nested(duckdb_type id, duckdb_logical_type *children, const char **names,
                                  idx_t count, idx_t size) {
    if (!count || (id != DUCKDB_TYPE_ENUM && !children)) return NULL;
    if ((id == DUCKDB_TYPE_ENUM || id == DUCKDB_TYPE_UNION || id == DUCKDB_TYPE_STRUCT) && !names) return NULL;
    logical *type = new_type(id, count);
    if (!type) return NULL;
    duckdb_logical_type result = &type->handle;
    type->size = size;
    for (idx_t i = 0; i < count; i++) {
        if (names && (!names[i] || !(type->members[i].name = copy_bytes(names[i], strlen(names[i]))))) goto fail;
        if (children && !(type->members[i].child = clone_type(children[i]))) goto fail;
    }
    return result;
fail:
    destroy_type(&result);
    return NULL;
}

static duckdb_logical_type list_type(duckdb_logical_type child) {
    return nested(DUCKDB_TYPE_LIST, &child, NULL, 1, 0);
}

static duckdb_logical_type array_type(duckdb_logical_type child, idx_t size) {
    return size ? nested(DUCKDB_TYPE_ARRAY, &child, NULL, 1, size) : NULL;
}

static duckdb_logical_type map_type(duckdb_logical_type key, duckdb_logical_type value) {
    duckdb_logical_type children[] = {key, value};
    return nested(DUCKDB_TYPE_MAP, children, NULL, 2, 0);
}

static duckdb_logical_type struct_type(duckdb_logical_type *children, const char **names, idx_t n) {
    return nested(DUCKDB_TYPE_STRUCT, children, names, n, 0);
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
    return i < member_count(t, id) ? clone_type(info(t)->members[i].child) : NULL;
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
static idx_t array_size(duckdb_logical_type t) { return ib_duck_type_id(t) == DUCKDB_TYPE_ARRAY ? info(t)->size : 0; }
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

static duckdb_type decimal_storage(duckdb_logical_type t) {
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
typedef struct {
    struct _duckdb_value handle;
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
static duckdb_logical_type value_type(duckdb_value v) { return payload(v) ? payload(v)->type : NULL; }
static duckdb_type value_id(duckdb_value v) { return ib_duck_type_id(value_type(v)); }

static value *new_value(duckdb_logical_type owned) {
    if (!owned) return NULL;
    value *v = allocate(sizeof(value));
    if (!v) {
        destroy_type(&owned);
        return NULL;
    }
    v->handle.internal_ptr = v;
    v->type = owned;
    return v;
}

static void destroy_value(duckdb_value *handle) {
    if (!handle || !*handle) return;
    value *v = payload(*handle);
    *handle = NULL;
    destroy_type(&v->type);
    free((void *)v->bytes.data);
    free(v);
}

bool ib_duck_is_null(duckdb_value v) { return value_id(v) == DUCKDB_TYPE_SQLNULL; }

static duckdb_value null_value(void) {
    value *v = new_value(ib_duck_type(DUCKDB_TYPE_SQLNULL));
    return v ? &v->handle : NULL;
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
static bool parse_integer(ib_string bytes, i128 *result) {
    const char *s = bytes.data;
    if (memchr(s, 0, bytes.size)) return false;
    while (isspace((unsigned char)*s)) s++;
    bool negative = *s == '-';
    unsigned base = 10;
    if (!negative && *s == '0') {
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
    int64_t places = n ? n + exponent - fractional : 0;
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
    if (id == DUCKDB_TYPE_VARCHAR) return parse_integer(payload(v)->bytes, out);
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

static double parse_real_text(const char *s, bool single) {
    while (isspace((unsigned char)*s)) s++;
    const char *unsigned_part = s + (*s == '+' || *s == '-');
    if (*unsigned_part == '0' && (unsigned_part[1] == 'x' || unsigned_part[1] == 'X')) return NAN;
    char *end;
    errno = 0;
    double result = single ? strtof(s, &end) : strtod(s, &end);
    if (end == s || (errno == ERANGE && (isinf(result) || result == 0))) return NAN;
    while (isspace((unsigned char)*end)) end++;
    return *end ? NAN : result;
}

static double parse_real(ib_string bytes, bool single) {
    const char *s = bytes.data;
    if (memchr(s, 0, bytes.size)) return NAN;
    if (!strchr(s, '_')) return parse_real_text(s, single);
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
    double result = parse_real_text(digits, single);
    free(digits);
    return result;
}

static double get_double(duckdb_value v) {
    switch (value_id(v)) {
    case DUCKDB_TYPE_FLOAT: case DUCKDB_TYPE_DOUBLE: return payload(v)->real;
    case DUCKDB_TYPE_DECIMAL: return decimal_to_double(payload(v)->decimal);
    case DUCKDB_TYPE_UHUGEINT: return uhuge_to_double(payload(v)->uhuge);
    case DUCKDB_TYPE_VARCHAR: return parse_real(payload(v)->bytes, false);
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
    if (value_id(v) == DUCKDB_TYPE_VARCHAR) return (float)parse_real(payload(v)->bytes, true);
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
#undef STORE
    case DUCKDB_TYPE_VARCHAR: case DUCKDB_TYPE_BLOB:
        memcpy(out, &payload(v)->bytes, sizeof(ib_string));
        return true;
    default: return false;
    }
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

void ib_duck_types_api(duckdb_ext_api_v1 *api) {
    api->duckdb_create_logical_type = ib_duck_type;
    api->duckdb_get_type_id = ib_duck_type_id;
    api->duckdb_destroy_logical_type = destroy_type;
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
    api->duckdb_array_type_array_size = array_size;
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
    api->duckdb_decimal_internal_type = decimal_storage;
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
    api->duckdb_is_null_value = ib_duck_is_null;
    api->duckdb_get_value_type = value_type;
    api->duckdb_destroy_value = destroy_value;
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
