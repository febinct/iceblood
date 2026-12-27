#include "vectors.h"
#include "timestamp.h"
#include "callbacks.h"
#include "packed.h"
#include "geometry.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* All incoming batches are flat. Vector references alias the whole tree of
   buffers, including logical sizes and later references made on children. */
typedef struct allocation {
    struct allocation *next;
    uint8_t bytes[];
} allocation;

typedef struct buffer {
    struct _duckdb_v2_arena arena;
    size_t refs;
    uint64_t type;
    idx_t capacity;
    void *data;
    uint64_t *valid;
    idx_t count, children, stride;
    struct buffer *child[];
} buffer;

/* A vector owns the handles of its children. Reference and clear replace
   buffers under those handles, so borrowed children stay valid. */
typedef struct vector {
    struct _duckdb_v2_vector handle;
    uint64_t tag;
    size_t *budget, remaining;
    logical *type;
    struct vector *parent;
    idx_t index, children;
    struct vector *child[];
} vector;

static buffer *storage(const vector *v) {
    return v->parent ? storage(v->parent)->child[v->index] : v->handle.internal_ptr;
}

typedef struct {
    struct _duckdb_v2_data_chunk handle;
    bool owned, keywords;
    size_t remaining;
    idx_t columns;
    idx_t rows; /* input cardinality, including nullary scalar calls */
    duckdb_v2_vector_handle args[];
} chunk;

typedef duckdb_v2_error_info_handle *error_slot;

_Static_assert(sizeof(bool) == 1, "DuckDB BOOLEAN requires one byte");

static DUCKDB_V2_ERROR invalid(error_slot err, const char *message) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, message);
}

static DUCKDB_V2_ERROR no_memory(error_slot err, const char *message) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, message);
}

/* DECIMAL storage tiers are part of the DuckDB v2 vector contract. */
static uint64_t physical(uint64_t type) {
    if (!ib_decimal(type)) return type;
    unsigned digits = (type >> 8) & 255;
    return digits <= 4 ? IB_SMALLINT : digits <= 9 ? IB_INTEGER : digits <= 18 ? IB_BIGINT : IB_HUGEINT;
}

static size_t width(uint64_t type) {
    switch (physical(type)) {
    case IB_BOOL: case IB_TINYINT: case IB_UTINYINT: return 1;
    case IB_SMALLINT: case IB_USMALLINT: return 2;
    case IB_INTEGER: case IB_UINTEGER: case IB_FLOAT: case IB_DATE: return 4;
    case IB_BIGINT: case IB_DOUBLE: case IB_UBIGINT: case IB_TIME:
    case IB_TIMESTAMP_S: case IB_TIMESTAMP_MS:
    case IB_TIMESTAMP: case IB_TIMESTAMPTZ: case IB_TIMESTAMP_NS: case IB_TIMESTAMPTZ_NS: return 8;
    case IB_HUGEINT: case IB_UHUGEINT: case IB_UUID: return sizeof(duckdb_v2_hugeint_t);
    case IB_INTERVAL: return sizeof(duckdb_v2_interval_t);
    case IB_VARCHAR: case IB_BLOB: case IB_JSON: case IB_GEOMETRY: return sizeof(duckdb_v2_bytes);
    case IB_LIST: case IB_MAP: return sizeof(duckdb_v2_list_entry);
    default: return 0; /* STRUCT has only a validity mask. */
    }
}

static bool variable(uint64_t type) {
    return type == IB_VARCHAR || type == IB_BLOB || type == IB_JSON || type == IB_GEOMETRY;
}

static size_t mask_size(idx_t count) {
    return (size_t)(count / 64 + (count % 64 != 0)) * sizeof(uint64_t);
}

static bool present(const buffer *b, idx_t row) {
    return (b->valid[row / 64] >> (row % 64)) & 1;
}

static void invalidate(buffer *b, idx_t row) {
    b->valid[row / 64] &= ~(UINT64_C(1) << (row % 64));
}

static DUCKDB_V2_ERROR arena_allocate(duckdb_v2_arena_handle arena, idx_t n, uint8_t **out, error_slot err) {
    if (!arena || !out || n > SIZE_MAX - sizeof(allocation))
        return invalid(err, "invalid arena allocation");
    allocation *a = malloc(sizeof(*a) + (size_t)n);
    if (!a) return no_memory(err, "out of memory allocating string");
    a->next = arena->internal_ptr;
    arena->internal_ptr = a;
    *out = a->bytes;
    return DUCKDB_V2_ERROR_NONE;
}

static void clear_arena(buffer *b) {
    allocation *a = b->arena.internal_ptr;
    while (a) {
        allocation *next = a->next;
        free(a);
        a = next;
    }
    b->arena.internal_ptr = NULL;
}

static void release_buffer(buffer *b) {
    if (--b->refs) return;
    for (idx_t i = 0; i < b->children; i++) release_buffer(b->child[i]);
    clear_arena(b);
    free(b->data);
    free(b->valid);
    free(b);
}

static bool reserve(buffer *b, idx_t n) {
    if (n <= b->capacity) return true;
    size_t stride = width(b->type);
    if (!stride && b->type != IB_STRUCT) return false;
    if (stride && n > SIZE_MAX / stride) return false;
    void *data = stride ? calloc((size_t)n, stride) : NULL;
    uint64_t *valid = malloc(mask_size(n));
    if ((!data && stride) || !valid) {
        free(data);
        free(valid);
        return false;
    }
    memset(valid, 0xff, mask_size(n));
    if (b->capacity) {
        if (stride) memcpy(data, b->data, b->capacity * stride);
        memcpy(valid, b->valid, mask_size(b->capacity));
    }
    free(b->data);
    free(b->valid);
    b->data = data;
    b->valid = valid;
    b->capacity = n;
    return true;
}

static buffer *new_buffer(uint64_t type, idx_t capacity, idx_t children) {
    buffer *b = calloc(1, sizeof(*b) + children * sizeof(*b->child));
    if (!b) return NULL;
    b->type = type;
    b->refs = 1;
    if (!reserve(b, capacity ? capacity : 1)) {
        free(b);
        return NULL;
    }
    return b;
}

void ib_duck_free_vector(duckdb_v2_vector_handle handle) {
    vector *v = (vector *)handle;
    if (!v) return;
    for (idx_t i = 0; i < v->children; i++)
        ib_duck_free_vector((duckdb_v2_vector_handle)v->child[i]);
    if (!v->parent) release_buffer(storage(v));
    ib_release(v->type);
    free(v);
}

/* Charge the expanded shape, including structs under lists. Repeated
   references to one logical type require separate physical storage. */
static bool charge(size_t *left, uint64_t kind, idx_t before, idx_t after, size_t bytes) {
    if (bytes > *left || after < before) return false;
    size_t room = *left - bytes, stride = width(kind);
    size_t masks = mask_size(after) - mask_size(before);
    if (masks > room || (stride && after - before > (room - masks) / stride)) return false;
    *left = room - masks - (after - before) * stride;
    return true;
}

static bool fits(size_t *left, const ib_registry *r, uint64_t tag, const logical *type, idx_t capacity) {
    if (!type) return false;
    const ib_nested_type *shape = ib_registry_get(r, tag);
    uint64_t kind = shape ? shape->kind : tag;
    size_t overhead = sizeof(vector) + sizeof(buffer);
    if (!charge(left, type->stride ? IB_STRUCT : kind, 0, capacity, overhead)) return false;
    if (!shape || kind == IB_GEOMETRY) return width(kind) != 0;
    if (kind == IB_MAP && !charge(left, IB_STRUCT, 0, 1, overhead + sizeof(vector *) + sizeof(buffer *) + sizeof("key") + sizeof("value")))
        return false;
    for (idx_t i = 0; i < shape->count; i++) {
        const ib_field *f = &shape->fields[i];
        size_t bytes = sizeof(vector *) + sizeof(buffer *) + (f->name ? strlen(f->name) + 1 : 0);
        if (bytes > *left) return false;
        *left -= bytes;
        idx_t rows = kind == IB_STRUCT ? capacity : 1;
        if (type->stride) {
            if (capacity > SIZE_MAX / type->stride) return false;
            rows = capacity * type->stride;
        }
        if (i >= type->count || !fits(left, r, f->type, type->fields[i].child, rows)) return false;
    }
    return true;
}

static vector *new_node(const ib_registry *r, uint64_t tag, const ib_nested_type *shape, logical *type,
                        idx_t capacity, idx_t count, size_t *budget) {
    uint64_t kind = shape ? shape->kind : tag;
    if (!type) return NULL;
    idx_t n = !shape || kind == IB_GEOMETRY ? 0 : kind == IB_STRUCT ? shape->count : 1;
    vector *v = calloc(1, sizeof(*v) + n * sizeof(*v->child));
    if (!v) return NULL;
    // ARRAY and STRUCT have a parent mask without a data buffer.
    v->handle.internal_ptr = new_buffer(type->stride ? IB_STRUCT : kind, capacity, n);
    if (!storage(v)) {
        free(v);
        return NULL;
    }
    v->tag = tag;
    v->remaining = 1u << 30;
    v->budget = budget ? budget : &v->remaining;
    storage(v)->count = count;
    storage(v)->stride = type->stride;
    v->type = ib_retain(type);
    for (idx_t i = 0; i < n; i++) {
        const ib_field *field = &shape->fields[i];
        if (kind == IB_MAP) {
            /* DuckDB exposes MAP as LIST of non-null STRUCT(key, value). */
            ib_field fields[] = {{"key", field[0].type}, {"value", field[1].type}};
            ib_nested_type entries = {IB_STRUCT, 2, fields};
            duckdb_v2_str names[] = {{"key", 3}, {"value", 5}};
            logical *parts[] = {type->fields[0].child, type->fields[1].child};
            logical *entry = ib_composite(IB_STRUCT, 2, names, parts);
            v->child[i] = new_node(r, 0, &entries, entry, 1, 0, v->budget);
            ib_release(entry);
        } else {
            idx_t stride = type->stride ? type->stride : kind == IB_STRUCT;
            v->child[i] = new_node(r, field->type, ib_registry_get(r, field->type), type->fields[i].child,
                                   stride ? capacity * stride : 1, count * stride, v->budget);
        }
        if (!v->child[i]) goto fail;
        buffer *b = storage(v);
        b->child[b->children++] = storage(v->child[i]);
        v->child[i]->parent = v;
        v->child[i]->index = i;
        v->child[i]->handle.internal_ptr = NULL;
        v->children++;
    }
    return v;
fail:
    ib_duck_free_vector(&v->handle);
    return NULL;
}

static duckdb_v2_vector_handle new_vector(const ib_registry *r, uint64_t tag, logical *type, idx_t capacity, idx_t count,
                                          size_t *budget) {
    vector *v = new_node(r, tag, ib_registry_get(r, tag), type, capacity, count, budget);
    return v ? &v->handle : NULL;
}

static bool resize(vector *v, idx_t count) {
    buffer *b = storage(v);
    if (count > b->capacity) {
        idx_t n = b->capacity <= SIZE_MAX / 2 ? b->capacity * 2 : count;
        if (n < count || !charge(v->budget, b->type, b->capacity, n, 0)) {
            n = count;
            if (!charge(v->budget, b->type, b->capacity, n, 0)) return false;
        }
        if (!reserve(b, n)) return false;
    }
    if (b->stride) {
        if (count > SIZE_MAX / b->stride || !resize(v->child[0], count * b->stride)) return false;
    } else if (b->type == IB_STRUCT) {
        for (idx_t i = 0; i < v->children; i++)
            if (!resize(v->child[i], count)) return false;
    }
    storage(v)->count = count;
    return true;
}

static bool set_null(vector *v, idx_t row) {
    if (row >= storage(v)->count) return false;
    invalidate(storage(v), row);
    idx_t stride = storage(v)->stride;
    if (stride) {
        for (idx_t i = 0; i < stride; ++i)
            if (!set_null(v->child[0], row * stride + i)) return false;
    } else if (storage(v)->type == IB_STRUCT) {
        for (idx_t i = 0; i < v->children; i++)
            if (!set_null(v->child[i], row)) return false;
    }
    return true;
}

static chunk *new_chunk(idx_t columns, idx_t rows) {
    if (columns > ((1u << 30) - sizeof(chunk)) / (sizeof(vector) + sizeof(buffer) + sizeof(duckdb_v2_vector_handle)))
        return NULL;
    chunk *c = calloc(1, sizeof(*c) + columns * sizeof(*c->args));
    if (c) {
        c->remaining = 1u << 30;
        c->columns = columns;
        c->rows = rows;
    }
    return c;
}

void ib_duck_free_chunk(duckdb_v2_data_chunk_handle handle) {
    chunk *c = (chunk *)handle;
    if (!c) return;
    for (idx_t i = 0; i < c->columns; i++) ib_duck_free_vector(c->args[i]);
    free(c);
}

duckdb_v2_vector_handle ib_duck_arg(duckdb_v2_data_chunk_handle handle, idx_t index) {
    chunk *c = (chunk *)handle;
    if (!c) return NULL;
    if (c->keywords && index >= c->columns - 1) {
        vector *v = (vector *)c->args[c->columns - 1];
        idx_t field = index - (c->columns - 1);
        return field < v->children ? &v->child[field]->handle : NULL;
    }
    return index < c->columns ? c->args[index] : NULL;
}

static const char *bytes_data(const duckdb_v2_bytes *s) {
    return s->value.inlined.length <= DUCKDB_V2_BYTES_INLINE_LENGTH
        ? s->value.inlined.inlined : s->value.pointer.ptr;
}

static bool put_bytes(buffer *b, idx_t row, const char *data, uint64_t size) {
    if (size > UINT32_MAX || (size && !data)) return false;
    duckdb_v2_bytes *s = (duckdb_v2_bytes *)b->data + row;
    if (size <= DUCKDB_V2_BYTES_INLINE_LENGTH) {
        memset(s, 0, sizeof(*s));
        s->value.inlined.length = (uint32_t)size;
        if (size) memcpy(s->value.inlined.inlined, data, size);
    } else {
        uint8_t *p;
        if (arena_allocate(&b->arena, size, &p, NULL)) return false;
        memcpy(p, data, size);
        s->value.pointer.ptr = (char *)p;
        s->value.pointer.length = (uint32_t)size;
        memcpy(s->value.pointer.prefix, p, sizeof(s->value.pointer.prefix));
    }
    return true;
}

bool ib_duck_utf8(const char *data, idx_t n) {
    if (!data && n) return false;
    const unsigned char *p = (const unsigned char *)data;
    while (n) {
        unsigned char lead = *p++;
        n--;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        unsigned extra = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (n < extra) return false;
        /* Exclude overlong encodings, surrogates and values beyond U+10FFFF. */
        if ((lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
            (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90)) return false;
        n -= extra;
        while (extra--) if ((*p++ & 0xc0) != 0x80) return false;
    }
    return true;
}

static DUCKDB_V2_ERROR validate_utf8(const duckdb_v2_str *text, error_slot err) {
    if (!text || !ib_duck_utf8(text->ptr, text->len)) return invalid(err, "invalid UTF-8");
    return DUCKDB_V2_ERROR_NONE;
}

/* The same conversion handles packed children, top-level slots and single
   values. Arithmetic on interval words is modulo 2^64, even for -1 day. */
static bool wide_word(uint64_t type) {
    return type == IB_UBIGINT || type == IB_INTERVAL || physical(type) == IB_HUGEINT || type == IB_UHUGEINT;
}

static ib_wide pack_interval(ib_interval x) {
    uint64_t hi = ((uint64_t)x.months << 32) + (uint64_t)x.days - (x.micros < 0);
    return (ib_wide){(uint64_t)x.micros, hi};
}

static ib_interval unpack_interval(ib_wide x) {
    uint64_t hi = x.hi + (x.lo >> 63);
    int32_t days = (int32_t)hi;
    return (ib_interval){(int64_t)x.lo, days, (int32_t)((hi - days) >> 32)};
}

static void put_word(buffer *b, idx_t i, ib_wide x) {
    switch (physical(b->type)) {
    case IB_BOOL: case IB_UTINYINT: ((uint8_t *)b->data)[i] = (uint8_t)x.lo; break;
    case IB_TINYINT: ((int8_t *)b->data)[i] = (int8_t)x.lo; break;
    case IB_SMALLINT: ((int16_t *)b->data)[i] = (int16_t)x.lo; break;
    case IB_USMALLINT: ((uint16_t *)b->data)[i] = (uint16_t)x.lo; break;
    case IB_DATE: case IB_INTEGER: ((int32_t *)b->data)[i] = (int32_t)x.lo; break;
    case IB_UINTEGER: ((uint32_t *)b->data)[i] = (uint32_t)x.lo; break;
    case IB_FLOAT: {
        double d;
        memcpy(&d, &x.lo, sizeof(d));
        ((float *)b->data)[i] = (float)d;
        break;
    }
    case IB_TIMESTAMP_S: case IB_TIMESTAMP_MS:
        ((int64_t *)b->data)[i] = ib_timestamp_ticks(b->type, (int64_t)x.lo);
        break;
    case IB_INTERVAL: {
        ib_interval t = unpack_interval(x);
        ((duckdb_v2_interval_t *)b->data)[i] = (duckdb_v2_interval_t){t.months, t.days, t.micros};
        break;
    }
    case IB_HUGEINT:
        ((duckdb_v2_hugeint_t *)b->data)[i] = (duckdb_v2_hugeint_t){x.lo, (int64_t)x.hi};
        break;
    case IB_UHUGEINT:
        ((duckdb_v2_uhugeint_t *)b->data)[i] = (duckdb_v2_uhugeint_t){x.lo, x.hi};
        break;
    default: memcpy((uint8_t *)b->data + 8 * i, &x.lo, 8); break;
    }
}

static ib_wide get_word(const buffer *b, idx_t i) {
    ib_wide x = {0};
    switch (physical(b->type)) {
    case IB_BOOL: case IB_UTINYINT: x.lo = ((uint8_t *)b->data)[i]; break;
    case IB_TINYINT: x.lo = ((int8_t *)b->data)[i]; break;
    case IB_SMALLINT: x.lo = ((int16_t *)b->data)[i]; break;
    case IB_USMALLINT: x.lo = ((uint16_t *)b->data)[i]; break;
    case IB_DATE: case IB_INTEGER: x.lo = ((int32_t *)b->data)[i]; break;
    case IB_UINTEGER: x.lo = ((uint32_t *)b->data)[i]; break;
    case IB_FLOAT: {
        double d = ((float *)b->data)[i];
        memcpy(&x.lo, &d, sizeof(d));
        break;
    }
    case IB_INTERVAL: {
        duckdb_v2_interval_t t = ((duckdb_v2_interval_t *)b->data)[i];
        return pack_interval((ib_interval){t.micros, t.days, t.months});
    }
    case IB_HUGEINT: case IB_UHUGEINT:
        memcpy(&x, (uint8_t *)b->data + 16 * i, 16);
        return x;
    default: memcpy(&x.lo, (uint8_t *)b->data + 8 * i, 8); break;
    }
    if (ib_decimal(b->type) && (int64_t)x.lo < 0) x.hi = UINT64_MAX;
    return x;
}

/* UUID in DuckDB is a signed HUGEINT with the sign bit inverted. */
static bool put_string(buffer *b, idx_t i, const char *p, size_t n) {
    if (b->type != IB_UUID) return put_bytes(b, i, p, n);
    if (!p || n != 16) return false;
    uint64_t hi = 0, lo = 0;
    for (unsigned j = 0; j < 8; j++) {
        hi = (hi << 8) | (uint8_t)p[j];
        lo = (lo << 8) | (uint8_t)p[j + 8];
    }
    ((duckdb_v2_hugeint_t *)b->data)[i] = (duckdb_v2_hugeint_t){lo, (int64_t)(hi ^ (UINT64_C(1) << 63))};
    return true;
}

static ib_string get_string(const buffer *b, idx_t i, char uuid[16]) {
    if (b->type != IB_UUID) {
        const duckdb_v2_bytes *s = (const duckdb_v2_bytes *)b->data + i;
        return (ib_string){bytes_data(s), s->value.inlined.length};
    }
    duckdb_v2_hugeint_t x = ((duckdb_v2_hugeint_t *)b->data)[i];
    uint64_t hi = (uint64_t)x.upper ^ (UINT64_C(1) << 63);
    for (unsigned j = 0; j < 8; j++) {
        uuid[7 - j] = (char)(hi >> (8 * j));
        uuid[15 - j] = (char)(x.lower >> (8 * j));
    }
    return (ib_string){uuid, 16};
}

static bool unpack(vector *v, idx_t row, ib_reader *r, bool tagged) {
    buffer *b = storage(v);
    if (row >= storage(v)->count) return false;
    if (tagged) {
        uint8_t valid;
        if (!ib_read_u8(r, &valid) || valid > 1) return false;
        if (!valid) return set_null(v, row);
    }
    b->valid[row / 64] |= UINT64_C(1) << (row % 64);
    if (b->stride) {
        uint32_t n;
        if (!ib_read_u32(r, &n) || n != b->stride) return false;
        for (idx_t i = 0; i < n; ++i)
            if (!unpack(v->child[0], row * n + i, r, true)) return false;
    } else if (b->type == IB_STRUCT) {
        for (idx_t i = 0; i < v->children; i++)
            if (!unpack(v->child[i], row, r, true)) return false;
    } else if (b->type == IB_LIST || b->type == IB_MAP) {
        uint32_t n;
        bool list = b->type == IB_LIST;
        vector *child = v->child[0];
        idx_t start = storage(child)->count;
        if (!ib_read_u32(r, &n) || n > (r->size - r->at) / (list ? 1 : 2) ||
            n > SIZE_MAX - start || !resize(child, start + n)) return false;
        ((duckdb_v2_list_entry *)b->data)[row] = (duckdb_v2_list_entry){start, n};
        for (idx_t i = 0; i < n; i++)
            if (!unpack(child, start + i, r, list)) return false;
    } else if (variable(b->type) || b->type == IB_UUID) {
        uint32_t n;
        if (!ib_read_u32(r, &n) || n > r->size - r->at ||
            !put_string(b, row, (const char *)r->data + r->at, n)) return false;
        r->at += n;
    } else {
        ib_wide x = {0};
        if (!ib_read_u64(r, &x.lo) || (wide_word(b->type) && !ib_read_u64(r, &x.hi))) return false;
        if (b->type == IB_UHUGEINT) x.hi ^= UINT64_C(1) << 63;
        put_word(b, row, x);
    }
    return true;
}

static bool pack(const vector *v, idx_t row, ib_writer *w, bool tagged) {
    const buffer *b = storage(v);
    /* The caller supplies the chunk or struct cardinality. List entries
       below are checked separately against their own child's size. */
    if (row >= b->capacity) return false;
    if (!present(b, row)) return tagged && ib_write_u8(w, 0);
    if (tagged && !ib_write_u8(w, 1)) return false;
    if (b->stride) {
        if (!ib_write_u32(w, b->stride)) return false;
        for (idx_t i = 0; i < b->stride; ++i)
            if (!pack(v->child[0], row * b->stride + i, w, true)) return false;
        return true;
    }
    if (b->type == IB_STRUCT) {
        for (idx_t i = 0; i < v->children; i++)
            if (!pack(v->child[i], row, w, true)) return false;
        return true;
    }
    if (b->type == IB_LIST || b->type == IB_MAP) {
        const vector *child = v->child[0];
        duckdb_v2_list_entry e = ((duckdb_v2_list_entry *)b->data)[row];
        if (e.offset > storage(child)->count || e.length > storage(child)->count - e.offset ||
            e.length > UINT32_MAX || !ib_write_u32(w, (uint32_t)e.length)) return false;
        for (idx_t i = 0; i < e.length; i++) {
            idx_t k = e.offset + i;
            if (b->type == IB_MAP && (k >= storage(child->child[0])->capacity || !present(storage(child->child[0]), k)))
                return false;
            if (!pack(child, k, w, b->type == IB_LIST)) return false;
        }
        return true;
    }
    if (variable(b->type) || b->type == IB_UUID) {
        char uuid[16];
        ib_string s = get_string(b, row, uuid);
        return s.data && s.size <= (512u << 20) && ((b->type != IB_VARCHAR && b->type != IB_JSON) || ib_duck_utf8(s.data, s.size)) &&
               ib_write_u32(w, (uint32_t)s.size) && ib_write(w, s.data, s.size);
    }
    ib_wide x = get_word(b, row);
    if (ib_coarse_timestamp(b->type)) {
        int64_t micros;
        return ib_timestamp_micros(b->type, (int64_t)x.lo, &micros) && ib_write_u64(w, micros);
    }
    if (b->type == IB_UHUGEINT) x.hi ^= UINT64_C(1) << 63;
    return ib_write_u64(w, x.lo) && (!wide_word(b->type) || ib_write_u64(w, x.hi));
}

static bool import_cell(vector *v, idx_t row, const ib_vector *in, idx_t i) {
    if (!in->valid[i]) return set_null(v, row);
    buffer *b = storage(v);
    b->valid[row / 64] |= UINT64_C(1) << (row % 64);
    if (v->children || variable(b->type) || b->type == IB_UUID) {
        ib_string s = ((const ib_string *)in->data)[i];
        if (!v->children) return put_string(b, row, s.data, s.size);
        ib_reader r = {(const uint8_t *)s.data, s.size, 0};
        return s.data && unpack(v, row, &r, false) && r.at == r.size;
    }
    ib_wide x;
    if (b->type == IB_INTERVAL) x = pack_interval(((const ib_interval *)in->data)[i]);
    else if (ib_decimal(b->type) || b->type == IB_HUGEINT || b->type == IB_UHUGEINT)
        x = ((const ib_wide *)in->data)[i];
    else x = (ib_wide){((const uint64_t *)in->data)[i], 0};
    put_word(b, row, x);
    return true;
}

static bool import_column(vector *v, const ib_vector *in, idx_t n) {
    buffer *b = storage(v);
    if (width(b->type) == 8 && !ib_decimal(b->type) && !ib_coarse_timestamp(b->type)) {
        if (n) memcpy(b->data, in->data, n * 8);
        for (idx_t i = 0; i < n; i++) if (!in->valid[i]) invalidate(b, i);
        return true;
    }
    for (idx_t i = 0; i < n; i++)
        if (!import_cell(v, i, in, i)) return false;
    return true;
}

static int32_t fail(ib_call *call, const char *message) {
    snprintf(call->error, IB_ERROR_SIZE, "%s", message);
    return 0;
}

typedef union { ib_wide wide; ib_interval interval; ib_string str; uint64_t word; } value_slot;

static bool import_default(vector *v, value_handle value, idx_t count) {
    value_slot slot;
    uint8_t valid;
    ib_vector cell = {v->tag, &slot, &valid};
    if (!ib_duck_value_get(value, v->type, &cell)) return false;
    for (idx_t row = 0; row < count; ++row)
        if (!import_cell(v, row, &cell, 0)) return false;
    return true;
}

int32_t ib_duck_input(ib_call *call, ib_duck_function *fn, duckdb_v2_data_chunk_handle *out) {
    *out = NULL;
    ib_registry view;
    const ib_registry *types = ib_input_types(fn, call, &view);
    if (!types) return 0;
    chunk *c = new_chunk(fn->desc.argc + !!fn->keywords.count, call->count);
    if (!c) return fail(call, "out of memory creating input chunk");
    c->keywords = fn->keywords.count != 0;
    for (idx_t i = 0; i < c->columns; i++) {
        bool omitted = (fn->desc.flags & IB_PARAMETERS) && !((fn->present >> i) & 1);
        const ib_vector *arg = omitted ? NULL : &call->args[i];
        uint64_t tag = arg ? arg->type : fn->default_tags[i];
        type_handle actual = NULL;
        if (!arg) ib_value_type(fn->defaults[i], &actual, NULL);
        logical *type = arg ? ib_argument(fn, types, i, arg) : ib_logical(actual);
        if (fits(&c->remaining, types, tag, type, call->count))
            c->args[i] = new_vector(types, tag, type, call->count, call->count, &c->remaining);
        ib_release(type);
        vector *v = (vector *)c->args[i];
        if (!v || !(arg ? import_column(v, arg, call->count) : import_default(v, fn->defaults[i], call->count))) {
            ib_duck_free_chunk(&c->handle);
            return fail(call, "cannot materialize DuckDB input vector");
        }
    }
    *out = &c->handle;
    return 1;
}

int32_t ib_duck_output(ib_call *call, ib_duck_function *fn, duckdb_v2_vector_handle *out) {
    size_t remaining = 1u << 30;
    ib_registry view;
    const ib_registry *types = fn->resolve_types ? ib_input_types(fn, call, &view) : fn->registry;
    if (!types) return 0;
    logical *type = fn->resolve_types ? ib_logical(ib_duck_type(types, call->out->type)) : ib_retain(fn->result);
    if (!fits(&remaining, types, call->out->type, type, call->count)) {
        ib_release(type);
        return fail(call, "DuckDB output exceeds memory limit");
    }
    *out = new_vector(types, call->out->type, type, call->count, call->count, NULL);
    ib_release(type);
    if (*out) ((vector *)*out)->remaining = remaining;
    if (!*out) return fail(call, "cannot allocate DuckDB output vector");
    return 1;
}

/* Each callback has one release hook across all columns. Own packed rows
   and copies of variable length data until the host has consumed them. */
typedef struct result_buffer {
    struct result_buffer *next;
    void *data;
    size_t total;
} result_buffer;

static void free_results(void *owner) {
    result_buffer *b = owner;
    while (b) {
        result_buffer *next = b->next;
        free(b->data);
        free(b);
        b = next;
    }
}

static bool keep_result(ib_call *call, void *data, size_t n) {
    result_buffer *head = call->owner;
    size_t total = head ? head->total : 0;
    result_buffer *buf = n <= (1u << 30) - total ? malloc(sizeof(*buf)) : NULL;
    if (!buf) {
        free(data);
        return false;
    }
    *buf = (result_buffer){head, data, total + n};
    call->owner = buf;
    call->release = free_results;
    return true;
}

static int32_t export_strings(ib_call *call, ib_vector *out, const buffer *b, idx_t offset) {
    ib_string *dst = out->data;
    char uuid[16];
    size_t total = 0;
    result_buffer *head = call->owner;
    size_t room = (1u << 30) - (head ? head->total : 0);
    for (idx_t i = 0; i < call->count; i++) {
        out->valid[i] = present(b, offset + i);
        if (!out->valid[i]) continue;
        ib_string s = get_string(b, offset + i, uuid);
        if (!s.data || s.size > (512u << 20) || s.size > room - total)
            return fail(call, "invalid DuckDB byte string");
        if ((b->type == IB_VARCHAR || b->type == IB_JSON) && !ib_duck_utf8(s.data, s.size))
            return fail(call, "invalid UTF-8 in DuckDB VARCHAR");
        total += s.size;
    }
    char *p = malloc(total ? total : 1);
    if (!p || !keep_result(call, p, total)) return fail(call, "cannot copy DuckDB byte strings");
    for (idx_t i = 0; i < call->count; i++) {
        if (!out->valid[i]) continue;
        ib_string s = get_string(b, offset + i, uuid);
        dst[i] = (ib_string){p, s.size};
        if (s.size) memcpy(p, s.data, s.size);
        p += s.size;
    }
    return 1;
}

static int32_t export_column(ib_call *call, ib_vector *out, const vector *v, idx_t offset) {
    const buffer *b = storage(v);
    if (offset > b->capacity || call->count > b->capacity - offset || out->type != v->tag)
        return fail(call, "DuckDB function returned wrong vector size or type");
    if (variable(b->type) || b->type == IB_UUID) return export_strings(call, out, b, offset);
    if (width(b->type) == 8 && !ib_decimal(b->type) && !ib_coarse_timestamp(b->type)) {
        if (call->count) memcpy(out->data, (const uint8_t *)b->data + offset * 8, call->count * 8);
        for (idx_t i = 0; i < call->count; i++) out->valid[i] = present(b, offset + i);
        return 1;
    }
    for (idx_t i = 0; i < call->count; i++) {
        out->valid[i] = present(b, offset + i);
        if (!out->valid[i]) continue;
        if (v->children) {
            ib_writer w = {0};
            if (!pack(v, offset + i, &w, false)) {
                free(w.data);
                return fail(call, "invalid DuckDB nested vector");
            }
            if (!keep_result(call, w.data, w.capacity)) return fail(call, "DuckDB result exceeds memory limit");
            ((ib_string *)out->data)[i] = (ib_string){(const char *)w.data, w.size};
        } else {
            ib_wide x = get_word(b, offset + i);
            if (ib_coarse_timestamp(b->type)) {
                if (!ib_timestamp_micros(b->type, (int64_t)x.lo, (int64_t *)out->data + i))
                    return fail(call, "DuckDB timestamp out of range");
            } else if (b->type == IB_INTERVAL) ((ib_interval *)out->data)[i] = unpack_interval(x);
            else if (ib_decimal(b->type) || b->type == IB_HUGEINT || b->type == IB_UHUGEINT)
                ((ib_wide *)out->data)[i] = x;
            else ((uint64_t *)out->data)[i] = x.lo;
        }
    }
    return 1;
}

int32_t ib_duck_store(ib_call *call, duckdb_v2_vector_handle out) {
    const vector *v = (const vector *)out;
    if (storage(v)->count != call->count) return fail(call, "DuckDB function returned wrong vector size or type");
    return export_column(call, call->out, v, 0);
}

/* A scratch or output chunk must fit a full callback batch (exec.BATCH). */
enum { CHUNK_CAPACITY = 4096 };

int32_t ib_duck_table_chunk(ib_call *call, const ib_registry *r, const ib_field *columns,
                            struct logical *const *types, idx_t count,
                            duckdb_v2_data_chunk_handle *out) {
    *out = NULL;
    chunk *c = new_chunk(count, 0);
    if (!c) return fail(call, "cannot allocate DuckDB table chunk");
    for (idx_t i = 0; i < count; i++) {
        if (!fits(&c->remaining, r, columns[i].type, types[i], CHUNK_CAPACITY)) {
            ib_duck_free_chunk(&c->handle);
            return fail(call, "DuckDB table chunk exceeds memory limit");
        }
    }
    for (idx_t i = 0; i < count; i++) {
        c->args[i] = new_vector(r, columns[i].type, types[i], CHUNK_CAPACITY, 0, &c->remaining);
        if (!c->args[i]) {
            ib_duck_free_chunk(&c->handle);
            return fail(call, "cannot allocate DuckDB table vector");
        }
    }
    *out = &c->handle;
    return 1;
}

int32_t ib_duck_copy_chunk(ib_call *call, const ib_registry *r, const ib_field *columns,
                           logical *const *types, idx_t offset, idx_t rows, duckdb_v2_data_chunk_handle *out) {
    chunk *c = new_chunk(call->argc, rows);
    if (!c) return fail(call, "cannot allocate COPY chunk");
    for (idx_t i = 0; i < c->columns; ++i) {
        uint64_t tag = columns[i].type;
        if (!fits(&c->remaining, r, tag, types[i], rows)) goto failure;
        c->args[i] = new_vector(r, tag, types[i], rows, rows, &c->remaining);
        if (!c->args[i]) goto failure;
        for (idx_t row = 0; row < rows; ++row)
            if (!import_cell((vector *)c->args[i], row, &call->args[i], offset + row)) goto failure;
    }
    *out = &c->handle;
    return 1;
failure:
    ib_duck_free_chunk(&c->handle);
    return fail(call, "cannot materialize DuckDB COPY batch");
}

bool ib_duck_chunk_matches(duckdb_v2_data_chunk_handle handle, const type_handle *types, idx_t count) {
    chunk *c = (chunk *)handle;
    if (!c || count != c->columns) return false;
    for (idx_t i = 0; i < count; ++i)
        if (!ib_same_type(((vector *)c->args[i])->type, ib_logical(types[i]))) return false;
    return true;
}

idx_t ib_duck_chunk_size(duckdb_v2_data_chunk_handle handle) {
    chunk *c = (chunk *)handle;
    return c->columns ? storage((vector *)c->args[0])->count : c->rows;
}

int32_t ib_duck_table_store(ib_call *call, duckdb_v2_data_chunk_handle handle, idx_t offset) {
    chunk *c = (chunk *)handle;
    idx_t n = ib_duck_chunk_size(handle);
    for (idx_t i = 0; i < c->columns; i++) {
        vector *v = (vector *)c->args[i];
        /* DuckDB takes cardinality from the first vector, including when
           the extension writes every other vector through raw pointers. */
        if (n > storage(v)->capacity)
            return fail(call, "DuckDB table batch exceeds column capacity");
        if (!export_column(call, &call->out[i], v, offset)) return 0;
    }
    return 1;
}

static DUCKDB_V2_ERROR vector_get_value(duckdb_v2_vector_handle handle, idx_t row, duckdb_v2_value_handle *out,
                                        error_slot err) {
    vector *v = (vector *)handle;
    if (!v || row >= storage(v)->count || !out) return invalid(err, "invalid value read");
    value_slot slot;
    uint8_t valid;
    ib_vector cell = {v->tag, &slot, &valid};
    char message[IB_ERROR_SIZE];
    ib_call call = {.count = 1, .out = &cell, .error = message};
    *out = NULL;
    if (export_column(&call, &cell, v, row)) *out = ib_duck_value(v->type, &cell);
    if (call.release) call.release(call.owner);
    return *out ? DUCKDB_V2_ERROR_NONE : invalid(err, "cannot read DuckDB vector value");
}

static DUCKDB_V2_ERROR vector_set_value(duckdb_v2_vector_handle handle, idx_t row, duckdb_v2_value_handle value,
                                        error_slot err) {
    vector *v = (vector *)handle;
    if (!v || row >= storage(v)->count || !value) return invalid(err, "invalid value write");
    value_slot slot;
    uint8_t valid;
    ib_vector cell = {v->tag, &slot, &valid};
    bool ok = ib_duck_value_get(value, v->type, &cell) && import_cell(v, row, &cell, 0);
    return ok ? DUCKDB_V2_ERROR_NONE : invalid(err, "cannot write DuckDB value of different type or invalid data");
}

static DUCKDB_V2_ERROR vector_view(duckdb_v2_vector_handle v, duckdb_v2_vector_view *view, error_slot err) {
    if (!v || !view) return invalid(err, "vector and view required");
    buffer *b = storage((vector *)v);
    *view = (duckdb_v2_vector_view){b->data, b->valid, NULL, storage((vector *)v)->count};
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_data(duckdb_v2_vector_handle v, void **data, error_slot err) {
    if (!v || !data) return invalid(err, "vector and data result required");
    *data = storage((vector *)v)->data;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_validity(duckdb_v2_vector_handle v, uint64_t **valid, error_slot err) {
    if (!v || !valid) return invalid(err, "vector and validity result required");
    *valid = storage((vector *)v)->valid;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_null(duckdb_v2_vector_handle v, idx_t row, error_slot err) {
    if (!v || !set_null((vector *)v, row)) return invalid(err, "vector row out of range");
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_type(duckdb_v2_vector_handle v, duckdb_v2_logical_type_handle *out, error_slot err) {
    if (!v || !out) return invalid(err, "vector and logical type result required");
    *out = &ib_retain(((vector *)v)->type)->handle;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_representation(duckdb_v2_vector_handle v, DUCKDB_V2_VECTOR_TYPE *kind, error_slot err) {
    if (!v || !kind) return invalid(err, "vector and representation result required");
    *kind = DUCKDB_V2_VECTOR_TYPE_FLAT;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR flatten(duckdb_v2_vector_handle v, error_slot err) {
    return v ? DUCKDB_V2_ERROR_NONE : invalid(err, "vector required");
}

static DUCKDB_V2_ERROR vector_size(duckdb_v2_vector_handle v, idx_t *size, error_slot err) {
    if (!v || !size) return invalid(err, "vector and size result required");
    *size = storage((vector *)v)->count;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR set_size(duckdb_v2_vector_handle v, idx_t size, error_slot err) {
    if (!v) return invalid(err, "vector required");
    if (!resize((vector *)v, size)) return no_memory(err, "cannot resize vector");
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_arena(duckdb_v2_vector_handle v, duckdb_v2_arena_handle *arena, error_slot err) {
    if (!v || !arena) return invalid(err, "vector and arena result required");
    buffer *b = storage((vector *)v);
    if (!variable(b->type)) return invalid(err, "arena requires VARCHAR or BLOB");
    *arena = &b->arena;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_children(duckdb_v2_vector_handle v, idx_t *n, error_slot err) {
    if (!v || !n) return invalid(err, "vector and child count required");
    *n = ((vector *)v)->children;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_child(duckdb_v2_vector_handle v, idx_t i, duckdb_v2_vector_handle *out, error_slot err) {
    if (!v || !out || i >= ((vector *)v)->children) return invalid(err, "child index out of range");
    *out = &((vector *)v)->child[i]->handle;
    return DUCKDB_V2_ERROR_NONE;
}

static void replace_buffer(vector *v, buffer *b) {
    buffer *old = storage(v);
    if (v->parent) storage(v->parent)->child[v->index] = b;
    else v->handle.internal_ptr = b;
    release_buffer(old);
}

static DUCKDB_V2_ERROR reference(duckdb_v2_vector_handle v, duckdb_v2_vector_handle src, error_slot err) {
    if (!v || !src) return invalid(err, "two vectors required");
    if (!ib_same_type(((vector *)v)->type, ((vector *)src)->type))
        return invalid(err, "cannot reference a vector of a different type");
    buffer *b = storage((vector *)src);
    b->refs++;
    replace_buffer((vector *)v, b);
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_vector(duckdb_v2_data_chunk_handle c, idx_t i, duckdb_v2_vector_handle *out,
                                    error_slot err) {
    if (!out || !(*out = ib_duck_arg(c, i))) return invalid(err, "vector index out of range");
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_size(duckdb_v2_data_chunk_handle handle, idx_t *n, error_slot err) {
    chunk *c = (chunk *)handle;
    if (!c || !n) return invalid(err, "chunk and size required");
    *n = ib_duck_chunk_size(handle);
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_capacity(duckdb_v2_data_chunk_handle handle, idx_t *n, error_slot err) {
    chunk *c = (chunk *)handle;
    if (!c || !n) return invalid(err, "chunk and capacity required");
    *n = c->rows;
    for (idx_t i = 0; i < c->columns; i++) {
        buffer *b = storage((vector *)c->args[i]);
        if (!i || b->capacity < *n) *n = b->capacity;
    }
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_columns(duckdb_v2_data_chunk_handle handle, idx_t *n, error_slot err) {
    if (!handle || !n) return invalid(err, "chunk and vector count required");
    *n = ((chunk *)handle)->columns;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_create(duckdb_v2_factory_handle factory, const duckdb_v2_logical_type_handle *types,
                                    idx_t n, duckdb_v2_data_chunk_handle *out, error_slot err) {
    if (!factory || !types || !n || !out) return invalid(err, "factory, types and chunk result required");
    *out = NULL;
    chunk *c = new_chunk(n, 0);
    if (!c) return no_memory(err, "cannot allocate chunk");
    c->owned = true;
    ib_registry r = {0};
    for (idx_t i = 0; i < n; i++) {
        uint64_t type = types[i] ? ib_duck_type_id(&r, types[i]) : 0;
        if (type && fits(&c->remaining, &r, type, ib_logical(types[i]), CHUNK_CAPACITY))
            c->args[i] = new_vector(&r, type, ib_logical(types[i]), CHUNK_CAPACITY, 0, &c->remaining);
        ib_registry_clear(&r);
        if (!c->args[i]) {
            ib_duck_free_chunk(&c->handle);
            return type ? no_memory(err, "cannot allocate vector") : invalid(err, "unsupported chunk type");
        }
    }
    *out = &c->handle;
    return DUCKDB_V2_ERROR_NONE;
}

static bool copy_column(vector *target, const vector *source, idx_t n) {
    buffer *src = storage(source);
    buffer *dst = storage(target);
    if (n > src->capacity || !resize(target, n)) return false;
    memcpy(dst->valid, src->valid, mask_size(n));
    if (!variable(src->type)) {
        if (src->data) memcpy(dst->data, src->data, width(src->type) * n);
    } else {
        duckdb_v2_bytes *strings = src->data;
        for (idx_t i = 0; i < n; i++) {
            if (!present(src, i)) continue;
            if (!put_bytes(dst, i, bytes_data(&strings[i]), strings[i].value.inlined.length)) return false;
        }
    }
    for (idx_t i = 0; i < source->children; i++) {
        idx_t rows = src->stride ? n * src->stride : src->type == IB_STRUCT ? n : storage(source->child[i])->count;
        if (!copy_column(target->child[i], source->child[i], rows)) return false;
    }
    return true;
}

static bool clear_vector(vector *v, idx_t minimum);

static DUCKDB_V2_ERROR vector_cast(factory_handle factory, duckdb_v2_vector_handle source,
                                    duckdb_v2_vector_handle target, DUCKDB_V2_CAST_MODE mode,
                                    bool *converted, error_slot cast_err, error_slot err) {
    vector *src = (vector *)source, *dst = (vector *)target;
    if (!factory || !src || !dst || src == dst ||
        (mode != DUCKDB_V2_CAST_MODE_NORMAL && mode != DUCKDB_V2_CAST_MODE_TRY))
        return invalid(err, "invalid vector cast arguments");
    if (cast_err) *cast_err = NULL;
    if (converted) *converted = true;
    bool to_geo = src->type->kind == IB_BLOB && dst->type->kind == IB_GEOMETRY;
    bool from_geo = src->type->kind == IB_GEOMETRY && dst->type->kind == IB_BLOB;
    if (!to_geo && !from_geo && !ib_same_storage(src->type, dst->type))
        return ib_duck_unsupported(err, "unsupported DuckDB vector cast");
    idx_t n = storage(src)->count;
    // A previous result may still be referenced by a different vector.
    if (!clear_vector(dst, storage(dst)->capacity) || !copy_column(dst, src, n))
        return no_memory(err, "cannot copy DuckDB cast result");
    if (!to_geo) return DUCKDB_V2_ERROR_NONE;
    buffer *b = storage(dst);
    for (idx_t i = 0; i < n; ++i) {
        if (!present(b, i)) continue;
        duckdb_v2_bytes *s = (duckdb_v2_bytes *)b->data + i;
        size_t size = s->value.inlined.length;
        char *data = (char *)bytes_data(s);
        if (ib_wkb(data, &size)) {
            // Removing EWKB SRIDs may move a value into inline storage.
            if (size <= DUCKDB_V2_BYTES_INLINE_LENGTH && s->value.inlined.length > DUCKDB_V2_BYTES_INLINE_LENGTH) {
                put_bytes(b, i, data, size);
            } else if (size > DUCKDB_V2_BYTES_INLINE_LENGTH) {
                s->value.pointer.length = (uint32_t)size;
                memcpy(s->value.pointer.prefix, data, sizeof(s->value.pointer.prefix));
            }
        } else {
            const char *message = "Could not convert BLOB to GEOMETRY: invalid WKB";
            if (mode == DUCKDB_V2_CAST_MODE_NORMAL) return ib_duck_fail(err, DUCKDB_V2_ERROR_TYPE_CONVERSION, message);
            if (converted) *converted = false;
            if (cast_err && !*cast_err) ib_duck_fail(cast_err, DUCKDB_V2_ERROR_TYPE_CONVERSION, message);
            invalidate(b, i);
        }
    }
    return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR ib_duck_chunk_copy(duckdb_v2_factory_handle factory, duckdb_v2_data_chunk_handle handle,
                                  duckdb_v2_data_chunk_handle *out, error_slot err) {
    chunk *src = (chunk *)handle;
    if (!factory || !src || !out) return invalid(err, "factory, chunk and copy result required");
    *out = NULL;
    idx_t rows = ib_duck_chunk_size(handle);
    chunk *c = new_chunk(src->columns, rows);
    if (!c) return no_memory(err, "cannot allocate chunk copy");
    c->owned = true;
    ib_registry r = {0};
    for (idx_t i = 0; i < c->columns; i++) {
        buffer *b = storage((vector *)src->args[i]);
        idx_t capacity = b->capacity < CHUNK_CAPACITY ? CHUNK_CAPACITY : b->capacity;
        const vector *source = (vector *)src->args[i];
        uint64_t tag = ib_duck_type_id(&r, &source->type->handle);
        if (tag && fits(&c->remaining, &r, tag, source->type, capacity))
            c->args[i] = new_vector(&r, tag, source->type, capacity, rows, &c->remaining);
        ib_registry_clear(&r);
        if (!c->args[i] || !copy_column((vector *)c->args[i], source, rows)) {
            ib_duck_free_chunk(&c->handle);
            return no_memory(err, "cannot copy vector");
        }
    }
    *out = &c->handle;
    return DUCKDB_V2_ERROR_NONE;
}

static buffer *empty_buffer(const buffer *source, idx_t minimum) {
    buffer *b = new_buffer(source->type, minimum, source->children);
    if (!b) return NULL;
    b->stride = source->stride;
    for (idx_t i = 0; i < source->children; i++) {
        buffer *child = empty_buffer(source->child[i], b->stride ? minimum * b->stride : b->type == IB_STRUCT ? minimum : 1);
        if (!child) {
            release_buffer(b);
            return NULL;
        }
        b->child[b->children++] = child;
    }
    return b;
}

static bool clear_vector(vector *v, idx_t minimum) {
    buffer *b = storage(v);
    if (b->refs > 1 || b->capacity < minimum) {
        buffer *empty = empty_buffer(b, minimum);
        if (!empty) return false;
        replace_buffer(v, empty);
        return true;
    }
    clear_arena(b);
    memset(b->valid, 0xff, mask_size(b->capacity));
    if (b->data) memset(b->data, 0, b->capacity * width(b->type));
    b->count = 0;
    for (idx_t i = 0; i < v->children; i++)
        if (!clear_vector(v->child[i], b->stride ? minimum * b->stride : b->type == IB_STRUCT ? minimum : 1)) return false;
    return true;
}

/* A clear can detach aliased buffers. Charge the retained capacities, so
   subsequent batches can reuse room released by the old references. */
static bool retained(const vector *v, size_t *left) {
    const buffer *b = storage(v);
    size_t bytes = sizeof(*v) + sizeof(*b) + v->children * (sizeof(vector *) + sizeof(buffer *));
    if (!charge(left, b->type, 0, b->capacity, bytes)) return false;
    for (idx_t i = 0; i < v->children; ++i)
        if (!retained(v->child[i], left)) return false;
    return true;
}

static DUCKDB_V2_ERROR chunk_clear(duckdb_v2_data_chunk_handle handle, error_slot err) {
    chunk *c = (chunk *)handle;
    if (!c) return invalid(err, "chunk required");
    for (idx_t i = 0; i < c->columns; i++) {
        if (!clear_vector((vector *)c->args[i], CHUNK_CAPACITY))
            return no_memory(err, "cannot clear referenced vector");
    }
    c->rows = 0;
    size_t remaining = 1u << 30;
    for (idx_t i = 0; i < c->columns; ++i) {
        if (!retained((vector *)c->args[i], &remaining)) {
            c->remaining = 0;
            return no_memory(err, "cleared DuckDB chunk exceeds memory limit");
        }
    }
    c->remaining = remaining;
    return DUCKDB_V2_ERROR_NONE;
}

DUCKDB_V2_ERROR ib_duck_scan_chunk(duckdb_v2_data_chunk_handle source, duckdb_v2_data_chunk_handle target,
                                   error_slot err) {
    DUCKDB_V2_ERROR status = chunk_clear(target, err);
    if (status || !source) return status;
    chunk *src = (chunk *)source, *dst = (chunk *)target;
    idx_t rows = ib_duck_chunk_size(source);
    for (idx_t i = 0; i < src->columns; ++i) {
        if (!copy_column((vector *)dst->args[i], (vector *)src->args[i], rows))
            return no_memory(err, "cannot scan DuckDB COPY batch");
    }
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_destroy(duckdb_v2_data_chunk_handle *handle) {
    if (handle) {
        if (*handle && !((chunk *)*handle)->owned) return DUCKDB_V2_ERROR_API;
        ib_duck_free_chunk(*handle);
        *handle = NULL;
    }
    return DUCKDB_V2_ERROR_NONE;
}

typedef struct {
    ib_duck_scalar_state state;
    duckdb_v2_data_chunk_handle args;
    duckdb_v2_vector_handle result;
} scalar_call;

typedef duckdb_v2_scalar_function_exec_info_handle exec_info;

static DUCKDB_V2_ERROR exec_user(exec_info info, void **data, error_slot err) {
    if (!info || !data) return invalid(err, "scalar info and user data result required");
    *data = ((scalar_call *)info->internal_ptr)->state.fn->user.ptr;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR exec_bind(exec_info info, void **data, error_slot err) {
    if (!info || !data) return invalid(err, "scalar info and bind data result required");
    *data = ((scalar_call *)info->internal_ptr)->state.bind.ptr;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR exec_init(exec_info info, void **data, error_slot err) {
    if (!info || !data) return invalid(err, "scalar info and init data result required");
    *data = ((scalar_call *)info->internal_ptr)->state.local.ptr;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR exec_count(exec_info info, idx_t *count, error_slot err) {
    if (!info || !count) return invalid(err, "scalar info and row count required");
    scalar_call *ctx = info->internal_ptr;
    *count = ((chunk *)ctx->args)->rows;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR exec_arg_count(exec_info info, idx_t *fixed, idx_t *variadic, idx_t *named, idx_t *kwargs,
                                      error_slot err) {
    if (!info) return invalid(err, "scalar info required");
    scalar_call *ctx = info->internal_ptr;
    if (fixed) *fixed = ctx->state.fn->positional;
    if (variadic) *variadic = ctx->state.fn->variadic;
    if (named) *named = ctx->state.fn->desc.argc - ctx->state.fn->positional - ctx->state.fn->variadic;
    if (kwargs) *kwargs = ctx->state.fn->keywords.count;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR exec_arg(exec_info info, idx_t index, duckdb_v2_vector_handle *out, error_slot err) {
    if (!info) return invalid(err, "scalar info required");
    return chunk_vector(((scalar_call *)info->internal_ptr)->args, index, out, err);
}

static DUCKDB_V2_ERROR exec_result(exec_info info, duckdb_v2_vector_handle *out, error_slot err) {
    if (!info || !out) return invalid(err, "scalar info and output vector required");
    *out = ((scalar_call *)info->internal_ptr)->result;
    return DUCKDB_V2_ERROR_NONE;
}

int32_t ib_duck_scalar(ib_call *call) {
    ib_duck_invocation inv;
    ib_duck_function *fn = ib_duck_signature(&inv, call->user, call);
    if (!fn) return 0;
    scalar_call ctx = {.state.fn = fn};
    int32_t ok = 0;
    if (!ib_duck_scalar_start(call, &ctx.state)) goto done;
    // DuckDB binds omitted defaults before strict null handling at execution.
    if (ib_duck_null_default(fn)) {
        if (call->count) memset(call->out->valid, 0, call->count);
        ok = 1;
        goto done;
    }
    if (!ib_duck_input(call, fn, &ctx.args) || !ib_duck_output(call, fn, &ctx.result)) goto done;
    struct _duckdb_v2_scalar_function_exec_info info = {&ctx};
    ib_duck_error_slot slot = {0};
    duckdb_v2_error_info_handle error = ib_duck_begin(&slot);
    fn->exec(&info, fn->context, &error);
    ok = ib_duck_finish(call, &error) && ib_duck_store(call, ctx.result);
done:
    ib_duck_release_data(ctx.state.local);
    ib_duck_release_data(ctx.state.bind);
    ib_duck_free_vector(ctx.result);
    ib_duck_free_chunk(ctx.args);
    return ok;
}

void ib_duck_vectors_api(duckdb_ext_api_v2 *api) {
    api->duckdb_v2_arena_allocate = arena_allocate;
    api->duckdb_v2_validate_utf8 = validate_utf8;
    api->duckdb_v2_data_chunk_create = chunk_create;
    api->duckdb_v2_data_chunk_destroy = chunk_destroy;
    api->duckdb_v2_data_chunk_copy = ib_duck_chunk_copy;
    api->duckdb_v2_data_chunk_clear = chunk_clear;
    api->duckdb_v2_data_chunk_get_capacity = chunk_capacity;
    api->duckdb_v2_data_chunk_get_size = chunk_size;
    api->duckdb_v2_data_chunk_get_vector = chunk_vector;
    api->duckdb_v2_data_chunk_get_vector_count = chunk_columns;
    api->duckdb_v2_vector_flatten = flatten;
    api->duckdb_v2_vector_flat_get_validity_mutable = vector_validity;
    api->duckdb_v2_vector_get_arena = vector_arena;
    api->duckdb_v2_vector_get_child = vector_child;
    api->duckdb_v2_vector_get_child_count = vector_children;
    api->duckdb_v2_vector_get_data_mutable = vector_data;
    api->duckdb_v2_vector_get_logical_type = vector_type;
    api->duckdb_v2_vector_get_size = vector_size;
    api->duckdb_v2_vector_get_vector_type = vector_representation;
    api->duckdb_v2_vector_get_view = vector_view;
    api->duckdb_v2_vector_get_value = vector_get_value;
    api->duckdb_v2_vector_set_value = vector_set_value;
    api->duckdb_v2_vector_reference = reference;
    api->duckdb_v2_vector_cast = vector_cast;
    api->duckdb_v2_vector_set_null = vector_null;
    api->duckdb_v2_vector_set_size = set_size;
    api->duckdb_v2_scalar_function_exec_get_arg = exec_arg;
    api->duckdb_v2_scalar_function_exec_get_arg_count = exec_arg_count;
    api->duckdb_v2_scalar_function_exec_get_bind_data = exec_bind;
    api->duckdb_v2_scalar_function_exec_get_init_data = exec_init;
    api->duckdb_v2_scalar_function_exec_get_result = exec_result;
    api->duckdb_v2_scalar_function_exec_get_row_count = exec_count;
    api->duckdb_v2_scalar_function_exec_get_user_data = exec_user;
}
