// DuckDB values own an Iceblood slot. Keep nested values packed, with a
// sparse index for random child access even on very long lists.
#include "types.h"
#include "timestamp.h"
#include "vectors.h"
#include "packed.h"
#include "geometry.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define OK DUCKDB_V2_ERROR_NONE
#define STEP 32

typedef struct {
    struct _duckdb_v2_value handle;
    atomic_size_t refs;
    logical *type, *payload;
    bool valid;
    union { uint64_t u; int64_t i; double d; ib_wide wide; ib_interval interval; ib_string str; } slot;
    idx_t count;
    uint32_t *index;
} value;

static value *info(value_handle h) { return h ? h->internal_ptr : NULL; }

static DUCKDB_V2_ERROR invalid(error_handle *err) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid DuckDB value, type or index");
}

static DUCKDB_V2_ERROR oom(error_handle *err) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate DuckDB value");
}

static bool bytes(const logical *t) {
    return t->count || t->kind == IB_VARCHAR || t->kind == IB_BLOB || t->kind == IB_UUID || t->kind == IB_GEOMETRY;
}

static size_t slot_size(const logical *t) {
    return bytes(t) || ib_decimal(t->kind) || t->kind == IB_INTERVAL ||
           t->kind == IB_HUGEINT || t->kind == IB_UHUGEINT ? 16 : 8;
}

// Takes ownership of the logical type.
static value *create(logical *type) {
    if (!type) return NULL;
    value *v = calloc(1, sizeof(*v));
    if (!v) {
        ib_release(type);
        return NULL;
    }
    v->handle.internal_ptr = v;
    atomic_init(&v->refs, 1);
    v->type = type;
    v->valid = true;
    return v;
}

value_handle ib_duck_value_copy(value_handle h) {
    if (h) atomic_fetch_add_explicit(&info(h)->refs, 1, memory_order_relaxed);
    return h;
}

static void release(value *v) {
    if (!v || atomic_fetch_sub(&v->refs, 1) != 1) return;
    if (bytes(v->type)) free((void *)v->slot.str.data);
    ib_release(v->type);
    ib_release(v->payload);
    free(v->index);
    free(v);
}

DUCKDB_V2_ERROR ib_duck_value_destroy(value_handle *h) {
    if (h) {
        release(info(*h));
        *h = NULL;
    }
    return OK;
}

static DUCKDB_V2_ERROR value_is_null(value_handle h, bool *out, error_handle *err) {
    if (!h || !out) return invalid(err);
    *out = !info(h)->valid;
    return OK;
}

static DUCKDB_V2_ERROR value_create_null(factory_handle factory, type_handle type, value_handle *out, error_handle *err) {
    if (!factory || !type || !out || ib_logical(type)->kind == IB_ANY) return invalid(err);
    value *v = create(ib_retain(ib_logical(type)));
    if (!v) return oom(err);
    v->valid = false;
    *out = &v->handle;
    return OK;
}

DUCKDB_V2_ERROR ib_value_type(value_handle h, type_handle *out, error_handle *err) {
    if (!h || !out) return invalid(err);
    *out = &ib_retain(info(h)->type)->handle;
    return OK;
}

logical *ib_type_payload(value_handle h) { return h ? info(h)->payload : NULL; }

static DUCKDB_V2_ERROR value_get_type(value_handle h, type_handle *out, error_handle *err) {
    if (!ib_type_payload(h) || !out) return invalid(err);
    *out = &ib_retain(info(h)->payload)->handle;
    return OK;
}

static DUCKDB_V2_ERROR wrap_type(logical *t, value_handle *out, error_handle *err) {
    value *v = create(ib_leaf(0));
    if (!v) return oom(err);
    v->payload = ib_retain(t);
    *out = &v->handle;
    return OK;
}

static DUCKDB_V2_ERROR value_create_type(factory_handle factory, type_handle type, value_handle *out, error_handle *err) {
    if (!factory || !type || !out) return invalid(err);
    return wrap_type(ib_logical(type), out, err);
}

static bool copy_bytes(value *v, const void *data, size_t n);

bool ib_varchar_param(value_handle h, duckdb_v2_str *out) {
    value *v = info(h);
    if (!v || !v->valid || v->type->kind != IB_VARCHAR) return false;
    *out = (duckdb_v2_str){v->slot.str.data, v->slot.str.size};
    return true;
}

static DUCKDB_V2_ERROR logical_type_get_param(type_handle h, idx_t i, duckdb_v2_identifier_t *name,
                                              value_handle *out, error_handle *err) {
    if (!h || !name || !out) return invalid(err);
    logical *t = ib_logical(h);
    *name = (duckdb_v2_str){0};
    if (t->stride && i == 1) {
        value *v = create(ib_leaf(IB_BIGINT));
        if (!v) return oom(err);
        v->slot.i = (int64_t)t->stride;
        *out = &v->handle;
        return OK;
    }
    if (ib_decimal(t->kind) && i < 2) {
        value *v = create(ib_leaf(IB_UTINYINT));
        if (!v) return oom(err);
        v->slot.u = i ? t->kind & 255 : (t->kind >> 8) & 255;
        *out = &v->handle;
        return OK;
    }
    if (t->crs && i == 0) {
        value *v = create(ib_leaf(IB_VARCHAR));
        if (!v || !copy_bytes(v, t->crs, strlen(t->crs))) { release(v); return oom(err); }
        *out = &v->handle;
        return OK;
    }
    if (i >= t->count) return invalid(err);
    const char *s = t->fields[i].name;
    if (s) *name = (duckdb_v2_str){s, strlen(s)};
    return wrap_type(t->fields[i].child, out, err);
}

static bool integer_kind(uint64_t k) {
    return k == IB_BOOL || k == IB_BIGINT || k == IB_INTEGER || k == IB_UBIGINT ||
           (k >= IB_TINYINT && k <= IB_UINTEGER);
}

bool ib_array_param(value_handle h, idx_t *out) {
    value *v = info(h);
    if (!v || !v->valid || !integer_kind(v->type->kind) || !v->slot.u || v->slot.u > 100000) return false;
    *out = v->slot.u;
    return true;
}

bool ib_decimal_param(value_handle h, uint8_t *out) {
    value *v = info(h);
    if (!v || !v->valid || !integer_kind(v->type->kind) || v->slot.u > 38) return false;
    *out = (uint8_t)v->slot.u;
    return true;
}

#define NUMBERS(X) \
    X(bool, BOOL, bool, i) X(tinyint, TINYINT, int8_t, i) X(smallint, SMALLINT, int16_t, i) \
    X(int, INTEGER, int32_t, i) X(bigint, BIGINT, int64_t, i) X(utinyint, UTINYINT, uint8_t, u) \
    X(usmallint, USMALLINT, uint16_t, u) X(uint, UINTEGER, uint32_t, u) X(ubigint, UBIGINT, uint64_t, u) \
    X(float, FLOAT, float, d) X(double, DOUBLE, double, d) X(date, DATE, int32_t, i) X(time, TIME, int64_t, i) \
    X(timestamp, TIMESTAMP, int64_t, i) X(timestamp_tz, TIMESTAMPTZ, int64_t, i) \
    X(timestamp_sec, TIMESTAMP_S, int64_t, i) X(timestamp_ms, TIMESTAMP_MS, int64_t, i) \
    X(timestamp_ns, TIMESTAMP_NS, int64_t, i) X(timestamp_tz_ns, TIMESTAMPTZ_NS, int64_t, i)

// Preserve all bits on the exact-type path. For a getter of a different
// integer width, check signedness and the range before narrowing.
static bool convert(const value *v, uint64_t kind, uint64_t *out) {
    if (!integer_kind(v->type->kind)) return false;
    uint64_t x = v->slot.u;
    bool negative = v->type->kind != IB_UBIGINT && v->slot.i < 0;
    switch (kind) {
    case IB_BOOL: *out = x != 0; return true;
    case IB_TINYINT: case IB_SMALLINT: case IB_INTEGER: case IB_BIGINT: {
        uint64_t max = kind == IB_TINYINT ? INT8_MAX : kind == IB_SMALLINT ? INT16_MAX :
                       kind == IB_INTEGER ? INT32_MAX : INT64_MAX;
        if ((negative ? ~x : x) > max) return false;
        break;
    }
    case IB_UTINYINT: case IB_USMALLINT: case IB_UINTEGER: case IB_UBIGINT:
        if (negative || x > (kind == IB_UTINYINT ? UINT8_MAX : kind == IB_USMALLINT ? UINT16_MAX :
                             kind == IB_UINTEGER ? UINT32_MAX : UINT64_MAX)) return false;
        break;
    default: return false;
    }
    *out = x;
    return true;
}

#define NUMBER(name, tag, ctype, field) \
static DUCKDB_V2_ERROR value_create_##name(factory_handle f, ctype x, value_handle *out, error_handle *err) { \
    if (!f || !out) return invalid(err); \
    value *v = create(ib_leaf(IB_##tag)); \
    if (!v) return oom(err); \
    v->slot.field = x; \
    *out = &v->handle; \
    return OK; \
} \
static DUCKDB_V2_ERROR value_get_##name(value_handle h, ctype *out, error_handle *err) { \
    value *v = info(h); \
    if (!v || !v->valid || !out) return invalid(err); \
    if (v->type->kind == IB_##tag) *out = (ctype)v->slot.field; \
    else { \
        uint64_t x; \
        if (!convert(v, IB_##tag, &x)) return invalid(err); \
        *out = (ctype)x; \
    } \
    return OK; \
}
NUMBERS(NUMBER)

static bool copy_bytes(value *v, const void *data, size_t n) {
    if ((!data && n) || n == SIZE_MAX) return false;
    char *s = malloc(n + 1);
    if (!s) return false;
    if (n) memcpy(s, data, n);
    s[n] = 0;
    v->slot.str = (ib_string){s, n};
    return true;
}

#define STRING(name, tag) \
static DUCKDB_V2_ERROR value_create_##name(factory_handle f, const duckdb_v2_str *s, value_handle *out, error_handle *err) { \
    if (!f || !s || !out || (!s->ptr && s->len) || (IB_##tag == IB_VARCHAR && !ib_duck_utf8(s->ptr, s->len))) \
        return invalid(err); \
    value *v = create(ib_leaf(IB_##tag)); \
    if (!v || !copy_bytes(v, s->ptr, s->len)) { release(v); return oom(err); } \
    *out = &v->handle; \
    return OK; \
} \
static DUCKDB_V2_ERROR value_get_##name(value_handle h, duckdb_v2_str *out, error_handle *err) { \
    value *v = info(h); \
    if (!v || !v->valid || !out || v->type->kind != IB_##tag) return invalid(err); \
    *out = (duckdb_v2_str){v->slot.str.data, v->slot.str.size}; \
    return OK; \
}
STRING(varchar, VARCHAR)
STRING(blob, BLOB)

#define WIDE(name, tag) \
static DUCKDB_V2_ERROR value_create_##name(factory_handle f, const duckdb_v2_##name##_t *x, value_handle *out, error_handle *err) { \
    if (!f || !x || !out) return invalid(err); \
    value *v = create(ib_leaf(IB_##tag)); \
    if (!v) return oom(err); \
    v->slot.wide = (ib_wide){x->lower, (uint64_t)x->upper}; \
    *out = &v->handle; \
    return OK; \
} \
static DUCKDB_V2_ERROR value_get_##name(value_handle h, duckdb_v2_##name##_t *out, error_handle *err) { \
    value *v = info(h); \
    if (!v || !v->valid || !out || v->type->kind != IB_##tag) return invalid(err); \
    out->lower = v->slot.wide.lo; \
    out->upper = v->slot.wide.hi; \
    return OK; \
}
WIDE(hugeint, HUGEINT)
WIDE(uhugeint, UHUGEINT)

static DUCKDB_V2_ERROR value_create_decimal(factory_handle f, const duckdb_v2_hugeint_t *x, uint8_t w,
                                             uint8_t s, value_handle *out, error_handle *err) {
    if (!f || !x || !out || !IB_DECIMAL(w, s)) return invalid(err);
    if (w <= 18) {
        int64_t max = w <= 4 ? INT16_MAX : w <= 9 ? INT32_MAX : INT64_MAX;
        int64_t lo = (int64_t)x->lower;
        if (lo > max || lo < -max - 1 || x->upper != (lo < 0 ? -1 : 0)) return invalid(err);
    }
    value *v = create(ib_leaf(IB_DECIMAL(w, s)));
    if (!v) return oom(err);
    v->slot.wide = (ib_wide){x->lower, (uint64_t)x->upper};
    *out = &v->handle;
    return OK;
}

static DUCKDB_V2_ERROR value_get_decimal(value_handle h, duckdb_v2_hugeint_t *out, uint8_t *w,
                                          uint8_t *s, error_handle *err) {
    value *v = info(h);
    if (!v || !v->valid || !out || !w || !s || !ib_decimal(v->type->kind)) return invalid(err);
    *out = (duckdb_v2_hugeint_t){v->slot.wide.lo, (int64_t)v->slot.wide.hi};
    *w = (uint8_t)(v->type->kind >> 8);
    *s = (uint8_t)v->type->kind;
    return OK;
}

static DUCKDB_V2_ERROR value_create_interval(factory_handle f, const duckdb_v2_interval_t *x,
                                              value_handle *out, error_handle *err) {
    if (!f || !x || !out) return invalid(err);
    value *v = create(ib_leaf(IB_INTERVAL));
    if (!v) return oom(err);
    v->slot.interval = (ib_interval){x->micros, x->days, x->months};
    *out = &v->handle;
    return OK;
}

static DUCKDB_V2_ERROR value_get_interval(value_handle h, duckdb_v2_interval_t *out, error_handle *err) {
    value *v = info(h);
    if (!v || !v->valid || !out || v->type->kind != IB_INTERVAL) return invalid(err);
    ib_interval x = v->slot.interval;
    *out = (duckdb_v2_interval_t){x.months, x.days, x.micros};
    return OK;
}

static DUCKDB_V2_ERROR value_create_uuid(factory_handle f, const duckdb_v2_hugeint_t *x,
                                          value_handle *out, error_handle *err) {
    if (!f || !x || !out) return invalid(err);
    uint8_t raw[16];
    for (unsigned i = 0; i < 8; ++i) {
        raw[7 - i] = (uint8_t)((uint64_t)x->upper >> (8 * i));
        raw[15 - i] = (uint8_t)(x->lower >> (8 * i));
    }
    raw[0] ^= 128;
    value *v = create(ib_leaf(IB_UUID));
    if (!v || !copy_bytes(v, raw, 16)) { release(v); return oom(err); }
    *out = &v->handle;
    return OK;
}

static DUCKDB_V2_ERROR value_get_uuid(value_handle h, duckdb_v2_hugeint_t *out, error_handle *err) {
    value *v = info(h);
    if (!v || !v->valid || !out || v->type->kind != IB_UUID || v->slot.str.size != 16) return invalid(err);
    const uint8_t *raw = (const uint8_t *)v->slot.str.data;
    uint64_t hi = 0, lo = 0;
    for (unsigned i = 0; i < 8; ++i) {
        hi = (hi << 8) | raw[i];
        lo = (lo << 8) | raw[i + 8];
    }
    *out = (duckdb_v2_hugeint_t){lo, (int64_t)(hi ^ (UINT64_C(1) << 63))};
    return OK;
}

static logical *child_type(logical *t, idx_t i) {
    return t->fields[i % t->count].child;
}

static bool wide(uint64_t kind) {
    return kind == IB_UBIGINT || kind == IB_HUGEINT || kind == IB_UHUGEINT ||
           kind == IB_INTERVAL || (ib_decimal(kind) && ((kind >> 8) & 255) > 18);
}

static ib_interval interval(uint64_t lo, uint64_t hi) {
    hi += lo >> 63;
    int32_t days = (int32_t)hi;
    return (ib_interval){(int64_t)lo, days, (int32_t)((hi - (uint64_t)days) >> 32)};
}

typedef enum { SKIP, CHECK, NORMALIZE } walk_mode;
static bool unique(logical *type, ib_string *keys, idx_t n);

// Validate every map once when indexing the packed value. Skipping over
// validated children and normalizing key copies need no duplicate checks.
static bool walk(ib_reader *r, logical *t, value *root, walk_mode mode) {
    if (t->count) {
        idx_t count = t->count;
        if (t->kind != IB_STRUCT) {
            uint32_t n;
            if (!ib_read_u32(r, &n) || (t->stride && n != t->stride)) return false;
            count = (idx_t)n * t->count;
        }
        if (count > r->size - r->at) return false;
        if (root && count) {
            root->count = count;
            root->index = malloc(((count + STEP - 1) / STEP) * sizeof(*root->index));
            if (!root->index) return false;
        }
        ib_string *keys = NULL;
        if (mode == CHECK && t->kind == IB_MAP && count > 2) {
            if (count / 2 > (512u << 20) / sizeof(*keys)) return false;
            keys = malloc((count / 2) * sizeof(*keys));
            if (!keys) return false;
        }
        bool ok = true;
        for (idx_t i = 0; i < count; ++i) {
            if (root && !(i % STEP)) root->index[i / STEP] = (uint32_t)r->at;
            bool key = t->kind == IB_MAP && !(i % 2);
            uint8_t valid;
            if (!ib_read_u8(r, &valid) || valid > 1 || (key && !valid)) { ok = false; break; }
            size_t start = r->at;
            if (valid && !walk(r, child_type(t, i), NULL, mode)) { ok = false; break; }
            if (keys && key) keys[i / 2] = (ib_string){(const char *)r->data + start, r->at - start};
        }
        if (ok && keys) ok = unique(t->fields[0].child, keys, count / 2);
        free(keys);
        return ok;
    }
    if (bytes(t)) {
        uint32_t n;
        if (!ib_read_u32(r, &n) || n > r->size - r->at || (t->kind == IB_UUID && n != 16)) return false;
        r->at += n;
        return true;
    }
    size_t start = r->at;
    uint64_t lo, hi = 0;
    if (!ib_read_u64(r, &lo) || (wide(t->kind) && !ib_read_u64(r, &hi))) return false;
    if (t->kind == IB_UBIGINT && hi) return false;
    if (mode == NORMALIZE && t->kind == IB_INTERVAL) {
        const int64_t day = INT64_C(86400000000);
        ib_interval x = interval(lo, hi);
        int64_t days = (int64_t)x.months * 30 + x.days + x.micros / day;
        int64_t micros = x.micros % day;
        if (micros < 0) { --days; micros += day; }
        memcpy((uint8_t *)r->data + start, &micros, 8);
        memcpy((uint8_t *)r->data + start + 8, &days, 8);
    }
    if (mode == NORMALIZE && (t->kind == IB_FLOAT || t->kind == IB_DOUBLE)) {
        double d;
        memcpy(&d, &lo, 8);
        if (d == 0) lo = 0;
        if (isnan(d)) lo = UINT64_C(0x7ff8000000000000);
        memcpy((uint8_t *)r->data + start, &lo, 8);
    }
    return true;
}

static bool index_value(value *v) {
    ib_reader r = {(const uint8_t *)v->slot.str.data, v->slot.str.size, 0};
    return r.size <= (512u << 20) && walk(&r, v->type, v, CHECK) && r.at == r.size;
}

value_handle ib_duck_value(logical *type, const ib_vector *arg) {
    if (!arg || !arg->valid || (*arg->valid && !arg->data)) return NULL;
    value *v = create(ib_retain(type));
    if (!v) return NULL;
    v->valid = *arg->valid;
    if (v->valid) {
        if (bytes(v->type)) {
            ib_string s;
            memcpy(&s, arg->data, sizeof(s));
            if (!copy_bytes(v, s.data, s.size) || (v->type->count && !index_value(v))) {
                release(v);
                return NULL;
            }
        } else {
            memcpy(&v->slot, arg->data, slot_size(v->type));
            if (ib_coarse_timestamp(type->kind)) v->slot.i = ib_timestamp_ticks(type->kind, v->slot.i);
        }
    }
    return &v->handle;
}

static DUCKDB_V2_ERROR value_cast(factory_handle factory, value_handle h, type_handle target, value_handle *out,
                                   error_handle *err) {
    value *src = info(h);
    logical *type = ib_logical(target);
    if (!factory || !src || !type || !out || type->kind == IB_ANY) return invalid(err);
    bool to_geo = src->type->kind == IB_BLOB && type->kind == IB_GEOMETRY;
    bool from_geo = src->type->kind == IB_GEOMETRY && type->kind == IB_BLOB;
    uint8_t valid = src->valid;
    ib_vector cell = {0, &src->slot, &valid};
    uint64_t word;
    if (valid && !to_geo && !from_geo && !ib_same_storage(src->type, type)) {
        if (!integer_kind(src->type->kind) || !integer_kind(type->kind))
            return ib_duck_unsupported(err, "unsupported DuckDB value cast");
        if (!convert(src, type->kind, &word))
            return ib_duck_fail(err, DUCKDB_V2_ERROR_TYPE_CONVERSION, "integer cast out of range");
        cell.data = &word;
    }
    if (valid && ib_coarse_timestamp(type->kind)) {
        // Same storage, possibly with a different alias. The source already
        // counts ticks and may exceed the range of a host timestamp.
        value *v = create(ib_retain(type));
        if (!v) return oom(err);
        v->slot.i = src->slot.i;
        *out = &v->handle;
        return OK;
    }
    value_handle copy = ib_duck_value(type, &cell);
    if (!copy) return oom(err);
    if (to_geo && valid) {
        ib_string *s = &info(copy)->slot.str;
        size_t n = s->size;
        if (!ib_wkb((char *)s->data, &n)) {
            ib_duck_value_destroy(&copy);
            return ib_duck_fail(err, DUCKDB_V2_ERROR_TYPE_CONVERSION, "Could not convert BLOB to GEOMETRY: invalid WKB");
        }
        s->size = n;
    }
    *out = copy;
    return OK;
}

bool ib_duck_value_get(value_handle h, logical *type, ib_vector *out) {
    value *v = info(h);
    if (!v || !out || !out->valid || !out->data) return false;
    if (!type || (v->valid && !ib_same_storage(v->type, type))) return false;
    *out->valid = v->valid;
    if (v->valid && ib_coarse_timestamp(type->kind)) {
        int64_t micros;
        if (!ib_timestamp_micros(type->kind, v->slot.i, &micros)) return false;
        memcpy(out->data, &micros, sizeof(micros));
    } else if (v->valid) memcpy(out->data, &v->slot, slot_size(v->type));
    return true;
}

static DUCKDB_V2_ERROR value_get_child_count(value_handle h, idx_t *out, error_handle *err) {
    if (!h || !out) return invalid(err);
    *out = info(h)->count;
    return OK;
}

static bool unpack(value *v, ib_reader *r) {
    logical *t = v->type;
    if (t->count) {
        size_t start = r->at;
        return walk(r, t, NULL, SKIP) && copy_bytes(v, r->data + start, r->at - start) && index_value(v);
    }
    if (bytes(t)) {
        uint32_t n;
        return ib_read_u32(r, &n) && n <= r->size - r->at && copy_bytes(v, r->data + r->at, n);
    }
    uint64_t lo, hi;
    if (!ib_read_u64(r, &lo)) return false;
    hi = (int64_t)lo < 0 ? UINT64_MAX : 0;
    if (wide(t->kind) && !ib_read_u64(r, &hi)) return false;
    if (t->kind == IB_UHUGEINT) hi ^= UINT64_C(1) << 63;
    if (t->kind == IB_INTERVAL) v->slot.interval = interval(lo, hi);
    else if (ib_coarse_timestamp(t->kind)) v->slot.i = ib_timestamp_ticks(t->kind, (int64_t)lo);
    else v->slot.wide = (ib_wide){lo, hi};
    return true;
}

static DUCKDB_V2_ERROR value_get_child(value_handle h, idx_t i, value_handle *out, error_handle *err) {
    value *v = info(h);
    if (!v || !out || i >= v->count) return invalid(err);
    ib_reader r = {(const uint8_t *)v->slot.str.data, v->slot.str.size, v->index[i / STEP]};
    uint8_t valid;
    for (idx_t j = i - i % STEP; j < i; ++j)
        if (!ib_read_u8(&r, &valid) || (valid && !walk(&r, child_type(v->type, j), NULL, SKIP))) return invalid(err);
    if (!ib_read_u8(&r, &valid)) return invalid(err);
    value *child = create(ib_retain(child_type(v->type, i)));
    if (!child) return oom(err);
    child->valid = valid;
    if (valid && !unpack(child, &r)) { release(child); return invalid(err); }
    *out = &child->handle;
    return OK;
}

// Integers up through 64 bits share an extended word in native slots.
// Widening within a signedness needs only the destination's packing rule.
static int integer_width(uint64_t kind) {
    switch (kind) {
    case IB_TINYINT: return 8;
    case IB_SMALLINT: return 16;
    case IB_INTEGER: return 32;
    case IB_BIGINT: return 64;
    case IB_UTINYINT: return -8;
    case IB_USMALLINT: return -16;
    case IB_UINTEGER: return -32;
    case IB_UBIGINT: return -64;
    default: return 0;
    }
}

static bool widens(logical *from, logical *to) {
    int src = integer_width(from->kind), dst = integer_width(to->kind);
    return (src > 0 && dst > src) || (src < 0 && dst < src);
}

static bool pack(ib_writer *w, logical *t, const value *v) {
    if (!v) return false;
    if (!v->valid) return ib_write_u8(w, 0);
    if ((!ib_same_type(t, v->type) && !widens(v->type, t)) || !ib_write_u8(w, 1)) return false;
    if (bytes(t)) {
        ib_string s = v->slot.str;
        if (!t->count && (s.size > UINT32_MAX || !ib_write_u32(w, (uint32_t)s.size))) return false;
        return ib_write(w, s.data, s.size);
    }
    if (ib_coarse_timestamp(t->kind)) {
        int64_t micros;
        return ib_timestamp_micros(t->kind, v->slot.i, &micros) && ib_write_u64(w, micros);
    }
    uint64_t lo = v->slot.u, hi = 0;
    if (t->kind == IB_INTERVAL) {
        ib_interval x = v->slot.interval;
        hi = ((uint64_t)x.months << 32) + (uint64_t)x.days - (lo >> 63);
    } else if (wide(t->kind) && t->kind != IB_UBIGINT) {
        hi = v->slot.wide.hi;
        if (t->kind == IB_UHUGEINT) hi ^= UINT64_C(1) << 63;
    }
    return ib_write_u64(w, lo) && (!wide(t->kind) || ib_write_u64(w, hi));
}

static int by_key(const void *a, const void *b) {
    const ib_string *x = a, *y = b;
    int order = memcmp(x->data, y->data, x->size < y->size ? x->size : y->size);
    return order ? order : (x->size > y->size) - (x->size < y->size);
}

static bool needs_normalization(const logical *t) {
    if (t->kind == IB_INTERVAL || t->kind == IB_FLOAT || t->kind == IB_DOUBLE) return true;
    for (idx_t i = 0; i < t->count; ++i)
        if (needs_normalization(t->fields[i].child)) return true;
    return false;
}

static bool unique(logical *type, ib_string *keys, idx_t n) {
    uint8_t *copy = NULL;
    bool ok = false;
    if (needs_normalization(type)) {
        // Key spans are disjoint slices of one checked, bounded value.
        size_t size = 0;
        for (idx_t i = 0; i < n; ++i) size += keys[i].size;
        copy = malloc(size);
        if (!copy) return false;
        size_t at = 0;
        for (idx_t i = 0; i < n; ++i) {
            memcpy(copy + at, keys[i].data, keys[i].size);
            ib_reader key = {copy + at, keys[i].size, 0};
            if (!walk(&key, type, NULL, NORMALIZE) || key.at != key.size) goto done;
            keys[i].data = (const char *)copy + at;
            at += keys[i].size;
        }
    }
    qsort(keys, n, sizeof(*keys), by_key);
    for (idx_t i = 1; i < n; ++i) if (!by_key(&keys[i - 1], &keys[i])) goto done;
    ok = true;
done:
    free(copy);
    return ok;
}

// Inferred types include typed NULLs. Only an explicit target permits
// assigning a NULL of an unrelated type. A missing handle is never a NULL.
static DUCKDB_V2_ERROR element(type_handle type, const value_handle *children, idx_t n,
                               logical **out, error_handle *err) {
    if ((n && !children) || (!n && !type)) return invalid(err);
    logical *target = ib_logical(type);
    for (idx_t i = 0; i < n; ++i) {
        value *v = info(children[i]);
        if (!v) return invalid(err);
        if (type && !v->valid) continue;
        if (!target || (!type && widens(target, v->type))) target = v->type;
        else if (!ib_same_type(target, v->type) && !widens(v->type, target))
            return ib_duck_fail(err, DUCKDB_V2_ERROR_QUERY_NOT_IMPLEMENTED,
                                "unsupported conversion between DuckDB collection element types");
    }
    *out = target;
    return OK;
}

static DUCKDB_V2_ERROR composite(logical *t, const value_handle *a, const value_handle *b,
                                  idx_t n, value_handle *out, error_handle *err) {
    if (!t) return invalid(err);
    value *v = create(t);
    if (!v) return oom(err);
    ib_writer w = {0};
    if (!out || n > UINT32_MAX || (n && !a) || (t->kind == IB_MAP && n && !b)) goto bad;
    if (t->kind != IB_STRUCT && !ib_write_u32(&w, (uint32_t)n)) goto bad;
    for (idx_t i = 0; i < n; ++i) {
        if (!pack(&w, t->fields[t->kind == IB_STRUCT ? i : 0].child, info(a[i]))) goto bad;
        if (b && !pack(&w, t->fields[1].child, info(b[i]))) goto bad;
    }
    v->slot.str = (ib_string){(const char *)w.data, w.size};
    if (!index_value(v)) { release(v); return invalid(err); }
    *out = &v->handle;
    return OK;
bad:
    free(w.data);
    release(v);
    return invalid(err);
}

static DUCKDB_V2_ERROR value_create_list(factory_handle f, type_handle type, const value_handle *a,
                                          idx_t n, value_handle *out, error_handle *err) {
    if (!f || n > UINT32_MAX) return invalid(err);
    logical *child;
    DUCKDB_V2_ERROR status = element(type, a, n, &child, err);
    if (status) return status;
    return composite(ib_composite(IB_LIST, 1, NULL, &child), a, NULL, n, out, err);
}

static DUCKDB_V2_ERROR value_create_array(factory_handle f, type_handle type, const value_handle *a,
                                           idx_t n, value_handle *out, error_handle *err) {
    if (!f || !n || n > 100000) return invalid(err);
    logical *child;
    DUCKDB_V2_ERROR status = element(type, a, n, &child, err);
    if (status) return status;
    logical *array = ib_composite(IB_LIST, 1, NULL, &child);
    if (array) array->stride = n;
    return composite(array, a, NULL, n, out, err);
}

static DUCKDB_V2_ERROR value_create_map(factory_handle f, type_handle keys, type_handle values,
                                         const value_handle *a, const value_handle *b, idx_t n,
                                         value_handle *out, error_handle *err) {
    if (!f || n > UINT32_MAX) return invalid(err);
    logical *children[2];
    DUCKDB_V2_ERROR status = element(keys, a, n, &children[0], err);
    if (!status) status = element(values, b, n, &children[1], err);
    if (status) return status;
    return composite(ib_composite(IB_MAP, 2, NULL, children), a, b, n, out, err);
}

static DUCKDB_V2_ERROR value_create_struct(factory_handle f, const duckdb_v2_identifier_t *names,
                                            const value_handle *a, idx_t n, value_handle *out, error_handle *err) {
    if (!f || !a || !n || n >= 4096) return invalid(err);
    logical **children = calloc(n, sizeof(*children));
    if (!children) return oom(err);
    for (idx_t i = 0; i < n; ++i) if (a[i]) children[i] = info(a[i])->type;
    logical *t = ib_composite(IB_STRUCT, n, names, children);
    free(children);
    return composite(t, a, NULL, n, out, err);
}

void ib_duck_values_api(duckdb_ext_api_v2 *api) {
#define INSTALL(name) api->duckdb_v2_##name = name
#define BOTH(name) INSTALL(value_get_##name); INSTALL(value_create_##name)
#define REGISTER(name, tag, ctype, field) INSTALL(value_get_##name); INSTALL(value_create_##name);
    NUMBERS(REGISTER)
    BOTH(type);
    BOTH(varchar);
    BOTH(blob);
    BOTH(hugeint);
    BOTH(uhugeint);
    BOTH(uuid);
    BOTH(interval);
    BOTH(decimal);
    INSTALL(logical_type_get_param);
    api->duckdb_v2_value_get_logical_type = ib_value_type;
    INSTALL(value_get_child_count);
    INSTALL(value_get_child);
    INSTALL(value_create_list);
    INSTALL(value_create_array);
    INSTALL(value_create_map);
    INSTALL(value_create_struct);
    INSTALL(value_create_null);
    INSTALL(value_cast);
    INSTALL(value_is_null);
    api->duckdb_v2_value_destroy = ib_duck_value_destroy;
#undef REGISTER
#undef BOTH
#undef INSTALL
}
