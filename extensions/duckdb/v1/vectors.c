#include "bridge.h"
#include "../packed.h"
#include "../timestamp.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* A vector can outlive the chunk it references. Keep its data, writable
   validity mask and all out-of-line strings under the same reference count. */
typedef struct allocation {
    struct allocation *next;
    size_t total;
    char bytes[];
} allocation;

/* One packed NULL may expand to a row in every child of a wide struct.
   Bound physical storage across the chunk, including later list growth.
   Referenced buffers keep their original account after the chunk dies. */
#define VECTOR_LIMIT (1u << 30)
typedef struct { size_t refs, bytes; } budget;

typedef struct {
    size_t refs;
    budget *account;
    duckdb_logical_type logical;
    duckdb_type type;
    idx_t capacity;
    void *data;
    allocation *strings;
    uint64_t *valid, *mask;
    idx_t children, size, stride;
    duckdb_vector child[];
} buffer;

typedef struct {
    struct _duckdb_data_chunk handle;
    idx_t columns, rows, capacity;
    budget *account;
    duckdb_vector args[];
} chunk;

typedef struct {
    struct _duckdb_selection_vector handle;
    idx_t count;
    sel_t rows[];
} selection;

_Static_assert(sizeof(bool) == 1 && sizeof(float) == 4 && sizeof(double) == 8, "DuckDB physical widths");

static int32_t fail(const char *message) {
    ib_duck_error(message);
    return 0;
}

static budget *new_budget(void) {
    budget *account = calloc(1, sizeof(*account));
    if (!account) ib_duck_error("out of memory creating DuckDB vector budget");
    else account->refs = 1;
    return account;
}

static void drop_budget(budget *account) {
    if (!--account->refs) free(account);
}

static bool fits(size_t used, size_t extra) {
    return extra <= VECTOR_LIMIT - used || fail("DuckDB vector memory limit exceeded");
}

static void free_bytes(void *head) {
    allocation *a = head;
    while (a) {
        allocation *next = a->next;
        free(a);
        a = next;
    }
}

static allocation *allocate_bytes(allocation *head, size_t n) {
    allocation *a = n <= SIZE_MAX - sizeof(*a) ? malloc(sizeof(*a) + n) : NULL;
    if (!a) ib_duck_error("out of memory copying DuckDB strings");
    else {
        a->next = head;
        a->total = (head ? head->total : 0) + sizeof(*a) + n;
    }
    return a;
}

static bool variable(duckdb_type type) {
    return type == DUCKDB_TYPE_VARCHAR || type == DUCKDB_TYPE_BLOB || type == DUCKDB_TYPE_GEOMETRY;
}

static bool list_type(duckdb_type type) {
    return type == DUCKDB_TYPE_LIST || type == DUCKDB_TYPE_MAP;
}

static size_t width(duckdb_type type) {
    switch (type) {
    case DUCKDB_TYPE_BOOLEAN: case DUCKDB_TYPE_TINYINT: case DUCKDB_TYPE_UTINYINT: return 1;
    case DUCKDB_TYPE_SMALLINT: case DUCKDB_TYPE_USMALLINT: return 2;
    case DUCKDB_TYPE_INTEGER: case DUCKDB_TYPE_UINTEGER: case DUCKDB_TYPE_FLOAT: return 4;
    case DUCKDB_TYPE_BIGINT: case DUCKDB_TYPE_UBIGINT: case DUCKDB_TYPE_DOUBLE: return 8;
    case DUCKDB_TYPE_HUGEINT: case DUCKDB_TYPE_UHUGEINT:
    case DUCKDB_TYPE_UUID: case DUCKDB_TYPE_INTERVAL: return 16;
    case DUCKDB_TYPE_DATE: return 4;
    case DUCKDB_TYPE_TIME: case DUCKDB_TYPE_TIMESTAMP: case DUCKDB_TYPE_TIMESTAMP_TZ:
    case DUCKDB_TYPE_TIMESTAMP_S: case DUCKDB_TYPE_TIMESTAMP_MS:
    case DUCKDB_TYPE_TIMESTAMP_NS: case DUCKDB_TYPE_TIMESTAMP_TZ_NS: return 8;
    case DUCKDB_TYPE_STRUCT: return 0;
    case DUCKDB_TYPE_LIST: case DUCKDB_TYPE_MAP: return sizeof(duckdb_list_entry);
    case DUCKDB_TYPE_VARCHAR: case DUCKDB_TYPE_BLOB: case DUCKDB_TYPE_GEOMETRY: return sizeof(duckdb_string_t);
    default: return 0;
    }
}

static bool is_valid(uint64_t *mask, idx_t row) {
    return !mask || ((mask[row / 64] >> (row % 64)) & 1);
}

static void set_validity(uint64_t *mask, idx_t row, bool valid) {
    if (!mask) return;
    uint64_t bit = UINT64_C(1) << (row % 64);
    if (valid) mask[row / 64] |= bit;
    else mask[row / 64] &= ~bit;
}

static void set_valid(uint64_t *mask, idx_t row) { set_validity(mask, row, true); }
static void set_invalid(uint64_t *mask, idx_t row) { set_validity(mask, row, false); }
static idx_t vector_size(void) { return IB_DUCK_VECTOR_SIZE; }

static size_t mask_bytes(idx_t capacity) {
    return (size_t)(capacity / 64 + (capacity % 64 != 0)) * sizeof(uint64_t);
}

/* NULL denotes an untouched all-valid vector. Reserve space up front so
   ensure_validity_writable, which has no error return, can always succeed. */
static uint64_t *writable_mask(buffer *b) {
    if (!b->valid) {
        memset(b->mask, 0xff, mask_bytes(b->capacity));
        b->valid = b->mask;
    }
    return b->valid;
}

static void clear_strings(buffer *b) {
    if (b->strings) {
        b->account->bytes -= b->strings->total;
        free_bytes(b->strings);
        b->strings = NULL;
    }
}

static void release_buffer(buffer *b) {
    if (--b->refs) return;
    for (idx_t i = 0; i < b->children; ++i) ib_duck_free_vector(b->child[i]);
    ib_duck_destroy_type(&b->logical);
    clear_strings(b);
    b->account->bytes -= mask_bytes(b->capacity) + width(b->type) * b->capacity;
    drop_budget(b->account);
    free(b->data);
    free(b->mask);
    free(b);
}

static buffer *child(buffer *b, idx_t i) { return b->child[i]->internal_ptr; }

/* An ARRAY has no list-entry buffer. Row i spans stride contiguous
   elements starting at i * stride, even when the parent is NULL. */
static bool array_rows(idx_t rows, idx_t stride, idx_t *out) {
    if (!stride || rows > VECTOR_LIMIT / stride) return fail("DuckDB ARRAY exceeds vector limit");
    *out = rows * stride;
    return true;
}

/* Preserve borrowed child handles across reserve. A struct's children are
   row-aligned, while a list's child has an independent size and capacity. */
static bool grow(buffer *b, idx_t capacity) {
    /* A struct child may have been independently sliced or referenced. */
    if (b->type == DUCKDB_TYPE_STRUCT)
        for (idx_t i = 0; i < b->children; ++i)
            if (!grow(child(b, i), capacity)) return false;
    if (b->stride) {
        idx_t elements;
        if (!array_rows(capacity, b->stride, &elements) || !grow(child(b, 0), elements)) return false;
    }
    if (capacity <= b->capacity) return true;
    size_t stride = width(b->type);
    if ((!stride && b->type != DUCKDB_TYPE_STRUCT && !b->stride) || (stride && capacity > SIZE_MAX / stride))
        return fail("unsupported DuckDB vector type or capacity");
    size_t masks = mask_bytes(capacity) - mask_bytes(b->capacity);
    size_t bytes = (capacity - b->capacity) * stride;
    if (!fits(b->account->bytes, masks) || !fits(b->account->bytes + masks, bytes)) return false;
    bool writable = b->valid != NULL;
    uint64_t *mask = realloc(b->mask, mask_bytes(capacity));
    if (!mask) return fail("out of memory creating DuckDB vector validity");
    b->mask = mask;
    if (writable) {
        memset((char *)mask + mask_bytes(b->capacity), 0xff, masks);
        b->valid = mask;
    }
    if (stride) {
        void *data = b->data ? realloc(b->data, capacity * stride) : calloc(capacity, stride);
        if (!data) return fail("out of memory creating DuckDB vector");
        if (b->capacity) memset((char *)data + b->capacity * stride, 0, bytes);
        b->data = data;
    }
    b->account->bytes += masks + bytes;
    b->capacity = capacity;
    return true;
}

static duckdb_vector make_vector(duckdb_logical_type type, idx_t capacity, budget *account);

static buffer *new_buffer(duckdb_logical_type type, idx_t capacity, budget *account) {
    duckdb_type id = ib_duck_type_id(type);
    idx_t n = list_type(id) || id == DUCKDB_TYPE_ARRAY ? 1 : id == DUCKDB_TYPE_STRUCT ? ib_duck_members(type) : 0;
    buffer *b = n <= (SIZE_MAX - sizeof(*b)) / sizeof(duckdb_vector)
        ? calloc(1, sizeof(*b) + n * sizeof(duckdb_vector)) : NULL;
    if (!b) {
        ib_duck_error("out of memory creating DuckDB vector");
        return NULL;
    }
    if (account) ++account->refs;
    else if (!(account = new_budget())) { free(b); return NULL; }
    b->account = account;
    b->refs = 1;
    b->type = id == DUCKDB_TYPE_DECIMAL ? ib_duck_decimal_storage(type) : id;
    b->logical = ib_duck_retain_type(type);
    if (!b->logical) goto error;
    b->stride = ib_duck_array_size(type);
    idx_t child_rows = list_type(id) ? vector_size() : capacity;
    if (b->stride && !array_rows(capacity ? capacity : 1, b->stride, &child_rows)) goto error;
    for (idx_t i = 0; i < n; ++i) {
        duckdb_logical_type t = id == DUCKDB_TYPE_MAP ? ib_duck_entry(type) : ib_duck_member(type, i);
        b->child[i] = make_vector(t, child_rows, account);
        if (id == DUCKDB_TYPE_MAP) ib_duck_destroy_type(&t);
        if (!b->child[i]) goto error;
        b->children++;
    }
    if (grow(b, capacity ? capacity : 1)) return b;
error:
    release_buffer(b);
    return NULL;
}

static duckdb_vector make_vector(duckdb_logical_type type, idx_t capacity, budget *account) {
    if (!type) return NULL;
    duckdb_vector v = malloc(sizeof(*v));
    if (!v) {
        ib_duck_error("out of memory creating DuckDB vector handle");
        return NULL;
    }
    v->internal_ptr = new_buffer(type, capacity, account);
    if (v->internal_ptr) return v;
    free(v);
    return NULL;
}

static duckdb_vector snapshot_vector(duckdb_logical_type type, idx_t capacity, budget *account) {
    duckdb_logical_type snapshot = ib_duck_clone_type(type);
    duckdb_vector v = make_vector(snapshot, capacity, account);
    ib_duck_destroy_type(&snapshot);
    return v;
}

static duckdb_vector create_vector(duckdb_logical_type type, idx_t capacity) {
    return snapshot_vector(type, capacity, NULL);
}

void ib_duck_free_vector(duckdb_vector v) {
    if (!v) return;
    release_buffer(v->internal_ptr);
    free(v);
}

static void destroy_vector(duckdb_vector *v) {
    if (!v) return;
    ib_duck_free_vector(*v);
    *v = NULL;
}

static void reference_vector(duckdb_vector dst, duckdb_vector src) {
    if (!dst || !src) return;
    buffer *b = src->internal_ptr;
    if (!ib_duck_equal(((buffer *)dst->internal_ptr)->logical, b->logical)) {
        ib_duck_error("DuckDB vector reference type mismatch");
        return;
    }
    b->refs++;
    release_buffer(dst->internal_ptr);
    dst->internal_ptr = b;
}

duckdb_logical_type ib_duck_vector_type(duckdb_vector v, idx_t count) {
    buffer *b = v ? v->internal_ptr : NULL;
    return b && count <= b->capacity ? b->logical : NULL;
}

static duckdb_logical_type vector_type(duckdb_vector v) {
    return ib_duck_clone_type(ib_duck_vector_type(v, 0));
}

static void *vector_data(duckdb_vector v) {
    return v ? ((buffer *)v->internal_ptr)->data : NULL;
}

static uint64_t *vector_validity(duckdb_vector v) {
    return v ? ((buffer *)v->internal_ptr)->valid : NULL;
}

static void ensure_writable(duckdb_vector v) {
    if (v) writable_mask(v->internal_ptr);
}

static chunk *new_chunk(idx_t columns, idx_t capacity) {
    chunk *c = columns <= (SIZE_MAX - sizeof(*c)) / sizeof(*c->args)
        ? calloc(1, sizeof(*c) + columns * sizeof(*c->args)) : NULL;
    if (!c) ib_duck_error("out of memory creating DuckDB chunk");
    else if (!(c->account = new_budget())) { free(c); return NULL; }
    else {
        c->columns = columns;
        c->capacity = capacity;
    }
    return c;
}

void ib_duck_free_chunk(duckdb_data_chunk handle) {
    chunk *c = (chunk *)handle;
    if (!c) return;
    for (idx_t i = 0; i < c->columns; ++i) ib_duck_free_vector(c->args[i]);
    drop_budget(c->account);
    free(c);
}

static duckdb_data_chunk create_chunk(duckdb_logical_type *types, idx_t columns) {
    if (columns && !types) return NULL;
    chunk *c = new_chunk(columns, vector_size());
    if (!c) return NULL;
    for (idx_t i = 0; i < columns; ++i) {
        c->args[i] = snapshot_vector(types[i], c->capacity, c->account);
        if (!c->args[i]) {
            ib_duck_free_chunk(&c->handle);
            return NULL;
        }
    }
    return &c->handle;
}

static void destroy_chunk(duckdb_data_chunk *handle) {
    if (!handle) return;
    ib_duck_free_chunk(*handle);
    *handle = NULL;
}

static duckdb_vector struct_child(duckdb_vector v, idx_t index) {
    buffer *b = v ? v->internal_ptr : NULL;
    return b && b->type == DUCKDB_TYPE_STRUCT && index < b->children ? b->child[index] : NULL;
}

static duckdb_vector array_child(duckdb_vector v) {
    buffer *b = v ? v->internal_ptr : NULL;
    return b && b->stride ? b->child[0] : NULL;
}

static duckdb_vector list_child(duckdb_vector v) {
    buffer *b = v ? v->internal_ptr : NULL;
    return b && list_type(b->type) ? b->child[0] : NULL;
}

static idx_t list_size(duckdb_vector v) { return list_child(v) ? ((buffer *)v->internal_ptr)->size : 0; }

static duckdb_state set_list_size(duckdb_vector v, idx_t size) {
    if (!list_child(v)) return DuckDBError;
    // DuckDB permits set_size before reserve. Check both bounds at read time.
    ((buffer *)v->internal_ptr)->size = size;
    return DuckDBSuccess;
}

/* Check the full row-aligned subtree before allocating. On initial creation
   lists also own a standard-size child. Later reserves grow it independently. */
static bool measure(duckdb_logical_type logical, idx_t rows, bool initial, size_t *bytes) {
    duckdb_type type = ib_duck_type_id(logical);
    size_t stride = width(type == DUCKDB_TYPE_DECIMAL ? ib_duck_decimal_storage(logical) : type);
    if (stride && rows > VECTOR_LIMIT / stride) return fail("DuckDB vector memory limit exceeded");
    if (!fits(*bytes, mask_bytes(rows))) return false;
    *bytes += mask_bytes(rows);
    if (!fits(*bytes, rows * stride)) return false;
    *bytes += rows * stride;
    if (type == DUCKDB_TYPE_ARRAY) {
        idx_t elements;
        return array_rows(rows, ib_duck_array_size(logical), &elements) &&
               measure(ib_duck_member(logical, 0), elements, initial, bytes);
    }
    if (type == DUCKDB_TYPE_STRUCT || (initial && list_type(type))) {
        if (type == DUCKDB_TYPE_MAP) {
            if (!fits(*bytes, mask_bytes(rows))) return false;
            *bytes += mask_bytes(rows);
        }
        for (idx_t j = 0; j < ib_duck_members(logical); ++j)
            if (!measure(ib_duck_member(logical, j), rows, initial, bytes)) return false;
    }
    return true;
}

static bool reserve(buffer *b, idx_t n) {
    buffer *items = child(b, 0);
    if (n <= items->capacity) return (!items->stride && items->type != DUCKDB_TYPE_STRUCT) || grow(items, n);
    idx_t capacity = items->capacity;
    while (capacity < n) {
        if (capacity > UINT64_MAX / 2) return fail("DuckDB list capacity overflow");
        capacity *= 2;
    }
    size_t bytes = items->account->bytes;
    return measure(items->logical, capacity - items->capacity, false, &bytes) && grow(items, capacity);
}

static duckdb_state list_reserve(duckdb_vector v, idx_t n) {
    return list_child(v) && reserve(v->internal_ptr, n) ? DuckDBSuccess : DuckDBError;
}

static bool list_bounds(buffer *b, duckdb_list_entry entry) {
    if (b->size > child(b, 0)->capacity || entry.offset > b->size || entry.length > b->size - entry.offset)
        return fail("DuckDB list entry out of bounds");
    return true;
}

static bool reset_vector(duckdb_vector v, idx_t capacity, budget *account) {
    buffer *b = v->internal_ptr;
    if (b->refs > 1 || b->capacity < capacity) {
        buffer *fresh = new_buffer(b->logical, capacity, account);
        if (!fresh) return false;
        v->internal_ptr = fresh;
        release_buffer(b);
        return true;
    }
    clear_strings(b);
    b->valid = NULL;
    b->size = 0;
    if (variable(b->type) || list_type(b->type)) memset(b->data, 0, b->capacity * width(b->type));
    if (b->stride) return reset_vector(b->child[0], b->capacity * b->stride, account);
    for (idx_t i = 0; i < b->children; ++i)
        if (!reset_vector(b->child[i], list_type(b->type) ? vector_size() : b->capacity, account)) return false;
    return true;
}

static void reset_chunk(duckdb_data_chunk handle) {
    chunk *c = (chunk *)handle;
    if (!c) return;
    c->rows = 0;
    for (idx_t i = 0; i < c->columns; ++i)
        if (!reset_vector(c->args[i], c->capacity, c->account)) return;
}

static idx_t chunk_columns(duckdb_data_chunk c) { return c ? ((chunk *)c)->columns : 0; }
idx_t ib_duck_chunk_size(duckdb_data_chunk c) { return c ? ((chunk *)c)->rows : 0; }

static duckdb_vector chunk_vector(duckdb_data_chunk c, idx_t col) {
    return col < chunk_columns(c) ? ((chunk *)c)->args[col] : NULL;
}

static void set_rows(duckdb_data_chunk handle, idx_t rows) {
    chunk *c = (chunk *)handle;
    if (!c) return;
    if (rows > c->capacity) {
        ib_duck_error("DuckDB chunk cardinality exceeds capacity");
        return;
    }
    for (idx_t i = 0; i < c->columns; ++i) {
        if (rows > ((buffer *)c->args[i]->internal_ptr)->capacity) {
            ib_duck_error("DuckDB chunk cardinality exceeds vector capacity");
            return;
        }
    }
    c->rows = rows;
}

static uint32_t string_length(duckdb_string_t s) { return s.value.inlined.length; }

static bool string_inlined(duckdb_string_t s) {
    return string_length(s) <= sizeof(s.value.inlined.inlined);
}

static const char *string_data(duckdb_string_t *s) {
    if (!s) return NULL;
    return string_inlined(*s) ? s->value.inlined.inlined : s->value.pointer.ptr;
}

static bool write_string(buffer *b, idx_t row, const char *data, idx_t n, bool check) {
    if (!variable(b->type) || row >= b->capacity || n > UINT32_MAX || (n && !data))
        return fail("invalid DuckDB string assignment");
    if (check && n && !ib_duck_utf8(data, n)) {
        set_invalid(writable_mask(b), row);
        return true;
    }
    duckdb_string_t s = {0};
    if (n <= sizeof(s.value.inlined.inlined)) {
        s.value.inlined.length = (uint32_t)n;
        if (n) memcpy(s.value.inlined.inlined, data, n);
    } else {
        if (!fits(b->account->bytes, sizeof(allocation) + n)) return false;
        allocation *a = allocate_bytes(b->strings, n);
        if (!a) return false;
        b->account->bytes += sizeof(*a) + n;
        b->strings = a;
        memcpy(a->bytes, data, n);
        s.value.pointer.length = (uint32_t)n;
        memcpy(s.value.pointer.prefix, data, sizeof(s.value.pointer.prefix));
        s.value.pointer.ptr = a->bytes;
    }
    ((duckdb_string_t *)b->data)[row] = s;
    return true;
}

static void assign_len(duckdb_vector v, idx_t i, const char *data, idx_t n) {
    if (!v) return;
    buffer *b = v->internal_ptr;
    write_string(b, i, data, n, b->type == DUCKDB_TYPE_VARCHAR);
}

static void assign(duckdb_vector v, idx_t i, const char *data) {
    if (v && data) write_string(v->internal_ptr, i, data, strlen(data), true);
    else ib_duck_error("invalid DuckDB string");
}

static void assign_unchecked(duckdb_vector v, idx_t i, const char *data, idx_t n) {
    if (v) write_string(v->internal_ptr, i, data, n, false);
}

static bool mark_null(buffer *b, idx_t row) {
    if (row >= b->capacity) return fail("DuckDB child vector out of bounds");
    set_invalid(writable_mask(b), row);
    for (idx_t i = 0; i < b->stride; ++i)
        if (!mark_null(child(b, 0), row * b->stride + i)) return false;
    if (b->type == DUCKDB_TYPE_STRUCT)
        for (idx_t i = 0; i < b->children; ++i)
            if (!mark_null(child(b, i), row)) return false;
    return true;
}

/* Lists and maps append to a single child vector. Map entries are structs
   even though the host stores just the alternating key and value. */
static bool append(buffer *b, idx_t row, idx_t count) {
    if (count > UINT64_MAX - b->size) return fail("DuckDB list length overflow");
    if (!reserve(b, b->size + count)) return false;
    ((duckdb_list_entry *)b->data)[row] = (duckdb_list_entry){b->size, count};
    b->size += count;
    return true;
}

static bool put_value(buffer *b, idx_t row, duckdb_value v) {
    if (!v) return false;
    if (ib_duck_is_null(v)) return mark_null(b, row);
    if (!ib_duck_equal(ib_duck_value_type(v), b->logical)) return false;
    if (b->stride) {
        for (idx_t i = 0; i < b->stride; ++i)
            if (!put_value(child(b, 0), row * b->stride + i, ib_duck_child(v, i))) return false;
        return true;
    }
    if (b->type == DUCKDB_TYPE_STRUCT) {
        for (idx_t j = 0; j < b->children; ++j)
            if (!put_value(child(b, j), row, ib_duck_child(v, j))) return false;
        return true;
    }
    if (list_type(b->type)) {
        bool map = b->type == DUCKDB_TYPE_MAP;
        idx_t start = b->size, count = ib_duck_children(v);
        buffer *items = child(b, 0);
        if ((map && count % 2) || !append(b, row, map ? count / 2 : count)) return false;
        for (idx_t j = 0; j < count; ++j) {
            buffer *dst = map ? child(items, j % 2) : items;
            if (!put_value(dst, start + (map ? j / 2 : j), ib_duck_child(v, j))) return false;
        }
        return true;
    }
    if (variable(b->type)) {
        ib_string s;
        return ib_duck_read_value(v, b->type, &s) && write_string(b, row, s.data, s.size, false);
    }
    return ib_duck_read_value(v, ib_duck_type_id(b->logical), (char *)b->data + row * width(b->type));
}

/* Repeat the first row (or first group of array children). Lists and
   strings share their original ranges, including under a fixed array. */
static void broadcast(buffer *b, idx_t group) {
    if (b->valid) {
        for (idx_t i = group; i < b->capacity; ++i) set_validity(b->valid, i, is_valid(b->valid, i % group));
    }
    if (b->stride) broadcast(child(b, 0), group * b->stride);
    else if (b->type == DUCKDB_TYPE_STRUCT) {
        for (idx_t i = 0; i < b->children; ++i) broadcast(child(b, i), group);
    } else {
        size_t stride = width(b->type);
        for (idx_t i = group; i < b->capacity; ++i)
            memcpy((char *)b->data + i * stride, (char *)b->data + (i % group) * stride, stride);
    }
}

static void reference_value(duckdb_vector v, duckdb_value value) {
    if (!v || !value) return;
    buffer *old = v->internal_ptr;
    buffer *b = new_buffer(old->logical, old->capacity < vector_size() ? vector_size() : old->capacity, old->account);
    if (!b) return;
    if (!put_value(b, 0, value)) {
        ib_duck_error("DuckDB value does not match vector type");
        release_buffer(b);
        return;
    }
    broadcast(b, 1);
    v->internal_ptr = b;
    release_buffer(old);
}

static duckdb_selection_vector create_selection(idx_t count) {
    selection *s = count <= (SIZE_MAX - sizeof(*s)) / sizeof(*s->rows)
        ? calloc(1, sizeof(*s) + count * sizeof(*s->rows)) : NULL;
    if (!s) {
        ib_duck_error("out of memory creating DuckDB selection");
        return NULL;
    }
    s->count = count;
    return &s->handle;
}

static void destroy_selection(duckdb_selection_vector sel) { free(sel); }
static sel_t *selection_data(duckdb_selection_vector sel) { return sel ? ((selection *)sel)->rows : NULL; }

static bool copy_row(buffer *src, buffer *dst, idx_t row, idx_t pos) {
    if (row >= src->capacity || pos >= dst->capacity) return fail("DuckDB selection index out of range");
    if (!is_valid(src->valid, row)) return mark_null(dst, pos);
    if (dst->valid) set_valid(dst->valid, pos);
    if (variable(src->type)) {
        duckdb_string_t *s = (duckdb_string_t *)src->data + row;
        return write_string(dst, pos, string_data(s), string_length(*s), false);
    }
    if (src->stride) {
        for (idx_t i = 0; i < src->stride; ++i)
            if (!copy_row(child(src, 0), child(dst, 0), row * src->stride + i, pos * dst->stride + i)) return false;
    } else if (src->type == DUCKDB_TYPE_STRUCT) {
        for (idx_t j = 0; j < src->children; ++j)
            if (!copy_row(child(src, j), child(dst, j), row, pos)) return false;
    } else if (list_type(src->type)) {
        duckdb_list_entry entry = ((duckdb_list_entry *)src->data)[row];
        idx_t base = dst->size;
        if (!list_bounds(src, entry) || !append(dst, pos, entry.length)) return false;
        for (idx_t j = 0; j < entry.length; ++j)
            if (!copy_row(child(src, 0), child(dst, 0), entry.offset + j, base + j)) return false;
    } else {
        size_t stride = width(src->type);
        memcpy((char *)dst->data + pos * stride, (char *)src->data + row * stride, stride);
    }
    return true;
}

static bool copy_rows(buffer *src, buffer *dst, selection *sel, idx_t count, idx_t start, idx_t pos) {
    if (!ib_duck_equal(src->logical, dst->logical) || start > count || (sel && count > sel->count) ||
        pos > dst->capacity || count - start > dst->capacity - pos)
        return fail("invalid DuckDB vector copy");
    for (idx_t i = start; i < count; ++i, ++pos)
        if (!copy_row(src, dst, sel ? sel->rows[i] : i, pos)) return false;
    return true;
}

static void copy_selection(duckdb_vector from, duckdb_vector to, duckdb_selection_vector sel,
                           idx_t count, idx_t start, idx_t pos) {
    if (!from || !to) return;
    buffer *src = from->internal_ptr, *dst = to->internal_ptr;
    if (src != dst && !src->children) {
        copy_rows(src, dst, (selection *)sel, count, start, pos);
        return;
    }
    if (start > count || pos > dst->capacity || count - start > dst->capacity - pos) {
        ib_duck_error("invalid DuckDB vector copy");
        return;
    }
    /* Overlap may be in a referenced child even with distinct parents. */
    buffer *tmp = new_buffer(src->logical, count - start, NULL);
    if (!tmp) return;
    if (copy_rows(src, tmp, (selection *)sel, count, start, 0))
        copy_rows(tmp, dst, NULL, count - start, 0, pos);
    release_buffer(tmp);
}

static void slice_vector(duckdb_vector v, duckdb_selection_vector sel, idx_t count) {
    if (!v) return;
    buffer *src = v->internal_ptr;
    if (count > src->capacity) {
        ib_duck_error("DuckDB selection exceeds vector capacity");
        return;
    }
    buffer *dst = new_buffer(src->logical, count, src->account);
    if (!dst) return;
    if (!copy_rows(src, dst, (selection *)sel, count, 0, 0)) {
        release_buffer(dst);
        return;
    }
    v->internal_ptr = dst;
    release_buffer(src);
}

/* Iceblood uses signed 64-bit slots even when a DuckDB extension declares
   narrow integer or float parameters. Reject values that would overflow. */
static bool put_number(buffer *b, idx_t i, int64_t x) {
    switch (b->type) {
    case DUCKDB_TYPE_BOOLEAN:
        ((bool *)b->data)[i] = x != 0;
        break;
    case DUCKDB_TYPE_TINYINT:
        if (x < INT8_MIN || x > INT8_MAX) return fail("DuckDB TINYINT argument out of range");
        ((int8_t *)b->data)[i] = (int8_t)x;
        break;
    case DUCKDB_TYPE_SMALLINT:
        if (x < INT16_MIN || x > INT16_MAX) return fail("DuckDB SMALLINT argument out of range");
        ((int16_t *)b->data)[i] = (int16_t)x;
        break;
    case DUCKDB_TYPE_DATE:
    case DUCKDB_TYPE_INTEGER:
        if (x < INT32_MIN || x > INT32_MAX) return fail("DuckDB INTEGER argument out of range");
        ((int32_t *)b->data)[i] = (int32_t)x;
        break;
    case DUCKDB_TYPE_UTINYINT:
        if (x < 0 || x > UINT8_MAX) return fail("DuckDB UTINYINT argument out of range");
        ((uint8_t *)b->data)[i] = (uint8_t)x;
        break;
    case DUCKDB_TYPE_USMALLINT:
        if (x < 0 || x > UINT16_MAX) return fail("DuckDB USMALLINT argument out of range");
        ((uint16_t *)b->data)[i] = (uint16_t)x;
        break;
    case DUCKDB_TYPE_UINTEGER:
        if (x < 0 || x > UINT32_MAX) return fail("DuckDB UINTEGER argument out of range");
        ((uint32_t *)b->data)[i] = (uint32_t)x;
        break;
    case DUCKDB_TYPE_FLOAT: {
        double d;
        memcpy(&d, &x, sizeof(d));
        float result = (float)d;
        if (isfinite(d) && !isfinite(result)) return fail("DuckDB FLOAT argument out of range");
        ((float *)b->data)[i] = result;
        break;
    }
    default: return fail("unsupported DuckDB numeric input type");
    }
    return true;
}

/* UUID uses RFC byte order in the host and a sign-biased HUGEINT in DuckDB. */
static bool put_uuid(buffer *b, idx_t i, const char *data, size_t size) {
    if (!data || size != 16) return fail("invalid DuckDB UUID input");
    const uint8_t *p = (const uint8_t *)data;
    uint64_t hi = 0, lo = 0;
    for (size_t j = 0; j < 8; ++j) {
        hi = hi << 8 | p[j];
        lo = lo << 8 | p[j + 8];
    }
    ((duckdb_hugeint *)b->data)[i] = (duckdb_hugeint){lo, (int64_t)(hi ^ (UINT64_C(1) << 63))};
    return true;
}

static void get_uuid(buffer *b, idx_t i, uint8_t out[16]) {
    duckdb_hugeint x = ((duckdb_hugeint *)b->data)[i];
    uint64_t hi = (uint64_t)x.upper ^ (UINT64_C(1) << 63);
    for (size_t j = 0; j < 8; ++j) {
        out[7 - j] = (uint8_t)(hi >> (8 * j));
        out[15 - j] = (uint8_t)(x.lower >> (8 * j));
    }
}

static bool coarse(duckdb_type type) {
    return type == DUCKDB_TYPE_TIMESTAMP_S || type == DUCKDB_TYPE_TIMESTAMP_MS;
}

static bool put_word(buffer *b, idx_t i, uint64_t x) {
    if (coarse(b->type)) x = ib_timestamp_ticks(ib_duck_exact_leaf(b->type), (int64_t)x);
    if (width(b->type) != 8) return put_number(b, i, (int64_t)x);
    memcpy((char *)b->data + 8 * i, &x, 8);
    return true;
}

/* Read packed values directly into the physical child vectors. A map has
   no validity byte on the intermediate key/value struct. */
static bool unpack(ib_reader *r, buffer *b, idx_t i, bool tagged) {
    if (tagged) {
        uint8_t tag;
        if (!ib_read_u8(r, &tag) || tag > 1) return false;
        if (!tag) return mark_null(b, i);
    }
    if (b->type == DUCKDB_TYPE_STRUCT) {
        for (idx_t j = 0; j < b->children; ++j)
            if (!unpack(r, child(b, j), i, true)) return false;
        return true;
    }
    uint32_t n;
    if (b->stride) {
        if (!ib_read_u32(r, &n) || n != b->stride) return fail("DuckDB ARRAY length mismatch");
        for (idx_t j = 0; j < n; ++j)
            if (!unpack(r, child(b, 0), i * n + j, true)) return false;
        return true;
    }
    if (list_type(b->type)) {
        idx_t base = b->size;
        bool map = b->type == DUCKDB_TYPE_MAP;
        if (!ib_read_u32(r, &n) || n > (r->size - r->at) / (map ? 2 : 1) || !append(b, i, n))
            return false;
        for (idx_t j = 0; j < n; ++j)
            if (!unpack(r, child(b, 0), base + j, !map)) return false;
        return true;
    }
    if (variable(b->type) || b->type == DUCKDB_TYPE_UUID) {
        if (!ib_read_u32(r, &n) || n > r->size - r->at) return false;
        const char *data = (const char *)r->data + r->at;
        r->at += n;
        return b->type == DUCKDB_TYPE_UUID ? put_uuid(b, i, data, n) : write_string(b, i, data, n, false);
    }
    uint64_t lo, hi;
    if (!ib_read_u64(r, &lo)) return false;
    if (width(b->type) != 16) {
        if (b->type == DUCKDB_TYPE_UBIGINT && (!ib_read_u64(r, &hi) || hi)) return false;
        return put_word(b, i, lo);
    }
    if (!ib_read_u64(r, &hi)) return false;
    if (b->type == DUCKDB_TYPE_INTERVAL) {
        hi += lo >> 63;
        int32_t days = (int32_t)hi;
        int32_t months = (int32_t)((hi - days) >> 32);
        ((duckdb_interval *)b->data)[i] = (duckdb_interval){months, days, (int64_t)lo};
    } else {
        if (b->type == DUCKDB_TYPE_UHUGEINT) hi ^= UINT64_C(1) << 63;
        ib_wide pair = {lo, hi};
        memcpy((char *)b->data + i * sizeof(pair), &pair, sizeof(pair));
    }
    return true;
}

static bool import_column(buffer *b, const ib_vector *in, idx_t offset, idx_t count) {
    const ib_string *strings = in->data;
    const int64_t *slots = in->data;
    bool decimal = ib_duck_type_id(b->logical) == DUCKDB_TYPE_DECIMAL;
    bool direct = width(b->type) == 8 && !decimal && !coarse(b->type);
    if (direct && count) memcpy(b->data, slots + offset, count * sizeof(int64_t));
    for (idx_t i = 0; i < count; ++i) {
        idx_t row = offset + i;
        if (!in->valid[row]) {
            if (!mark_null(b, i)) return false;
        } else if (direct) {
            continue;
        } else if (b->children) {
            ib_reader r = {(const uint8_t *)strings[row].data, strings[row].size, 0};
            if (!r.data || !unpack(&r, b, i, false) || r.at != r.size) return fail("invalid DuckDB nested input");
        } else if (variable(b->type)) {
            if (!write_string(b, i, strings[row].data, strings[row].size, false)) return false;
        } else if (b->type == DUCKDB_TYPE_UUID) {
            if (!put_uuid(b, i, strings[row].data, strings[row].size)) return false;
        } else if (b->type == DUCKDB_TYPE_INTERVAL) {
            ib_interval x = ((const ib_interval *)in->data)[row];
            ((duckdb_interval *)b->data)[i] = (duckdb_interval){x.months, x.days, x.micros};
        } else if (width(b->type) == 16) {
            memcpy((char *)b->data + 16 * i, (const char *)in->data + 16 * row, 16);
        } else if (decimal) {
            if (!put_word(b, i, ((const ib_wide *)in->data)[row].lo)) return false;
        } else if (!put_word(b, i, slots[row])) return false;
    }
    return true;
}

/* Chunks and referenced vectors can outlive the query result. Import
   into independent buffers, including strings in nested children. */
duckdb_data_chunk ib_duck_query_chunk(const ib_query_result *result, duckdb_logical_type *types,
                                      idx_t offset, idx_t count) {
    if (offset > result->count || count > result->count - offset || count > vector_size()) return NULL;
    chunk *c = new_chunk(result->schema.count, count);
    if (!c) return NULL;
    c->rows = count;
    for (idx_t i = 0; i < c->columns; ++i) {
        c->args[i] = make_vector(types[i], count, c->account);
        if (!c->args[i] || !import_column(c->args[i]->internal_ptr, &result->columns[i], offset, count)) {
            ib_duck_free_chunk(&c->handle);
            return NULL;
        }
    }
    return &c->handle;
}

int32_t ib_duck_input_slice(ib_call *call, idx_t offset, idx_t count, duckdb_data_chunk *out) {
    ib_duck_function *fn = call->user;
    *out = NULL;
    if (offset > call->count || count > call->count - offset || count > vector_size() ||
        call->argc > IB_MAX_ARGS ||
        ((fn->desc.flags & IB_VARIADIC) ? call->argc + 1 < fn->desc.argc : call->argc != fn->desc.argc)) return fail("invalid DuckDB input batch");
    chunk *c = new_chunk(call->argc, count);
    if (!c) return 0;
    c->rows = count;
    for (idx_t i = 0; i < c->columns; ++i) {
        duckdb_logical_type type = ib_duck_argument(call, i);
        if (!type) {
            ib_duck_free_chunk(&c->handle);
            return fail("DuckDB input type mismatch");
        }
        c->args[i] = make_vector(type, count, c->account);
        ib_duck_destroy_type(&type);
        if (!c->args[i] || !import_column(c->args[i]->internal_ptr, &call->args[i], offset, count)) {
            ib_duck_free_chunk(&c->handle);
            return 0;
        }
    }
    *out = &c->handle;
    return 1;
}

int32_t ib_duck_output(ib_call *call, idx_t count, duckdb_vector *out) {
    ib_duck_function *fn = call->user;
    *out = NULL;
    if (count > vector_size() || count > call->count || fn->desc.result != call->out->type)
        return fail("invalid DuckDB output batch");
    *out = make_vector(fn->result, count, NULL);
    return *out != NULL;
}

static int64_t get_number(buffer *b, idx_t i) {
    switch (b->type) {
    case DUCKDB_TYPE_BOOLEAN: /* Preserve noncanonical bytes for the host's BOOLEAN check. */
    case DUCKDB_TYPE_UTINYINT: return ((uint8_t *)b->data)[i];
    case DUCKDB_TYPE_TINYINT: return ((int8_t *)b->data)[i];
    case DUCKDB_TYPE_SMALLINT: return ((int16_t *)b->data)[i];
    case DUCKDB_TYPE_USMALLINT: return ((uint16_t *)b->data)[i];
    case DUCKDB_TYPE_DATE:
    case DUCKDB_TYPE_INTEGER: return ((int32_t *)b->data)[i];
    case DUCKDB_TYPE_UINTEGER: return ((uint32_t *)b->data)[i];
    case DUCKDB_TYPE_FLOAT: {
        double d = ((float *)b->data)[i];
        int64_t bits;
        memcpy(&bits, &d, sizeof(bits));
        return bits;
    }
    default: return fail("unsupported DuckDB numeric output type");
    }
}

static uint64_t get_word(buffer *b, idx_t i) {
    if (width(b->type) != 8) return (uint64_t)get_number(b, i);
    uint64_t x;
    memcpy(&x, (char *)b->data + 8 * i, 8);
    return x;
}

static bool timestamp_result(buffer *b, idx_t i, int64_t *micros) {
    return ib_timestamp_micros(ib_duck_exact_leaf(b->type), (int64_t)get_word(b, i), micros) ||
           fail("DuckDB timestamp out of range");
}

static bool pack(ib_writer *w, buffer *b, idx_t i, bool tagged) {
    if (i >= b->capacity) return fail("DuckDB child vector out of bounds");
    bool valid = is_valid(b->valid, i);
    if (tagged && !ib_write_u8(w, valid)) return false;
    if (!valid) return tagged || fail("NULL DuckDB map entry");
    if (b->stride) {
        if (!ib_write_u32(w, b->stride)) return false;
        for (idx_t j = 0; j < b->stride; ++j)
            if (!pack(w, child(b, 0), i * b->stride + j, true)) return false;
        return true;
    }
    if (b->type == DUCKDB_TYPE_STRUCT) {
        for (idx_t j = 0; j < b->children; ++j)
            if (!pack(w, child(b, j), i, true)) return false;
        return true;
    }
    if (list_type(b->type)) {
        duckdb_list_entry entry = ((duckdb_list_entry *)b->data)[i];
        if (!list_bounds(b, entry) || entry.length > UINT32_MAX || !ib_write_u32(w, entry.length)) return false;
        for (idx_t j = 0; j < entry.length; ++j)
            if (!pack(w, child(b, 0), entry.offset + j, b->type == DUCKDB_TYPE_LIST)) return false;
        return true;
    }
    if (variable(b->type)) {
        duckdb_string_t *s = (duckdb_string_t *)b->data + i;
        uint32_t n = string_length(*s);
        return string_data(s) && ib_write_u32(w, n) && ib_write(w, string_data(s), n);
    }
    if (b->type == DUCKDB_TYPE_UUID) {
        uint8_t bytes[16];
        get_uuid(b, i, bytes);
        return ib_write_u32(w, sizeof(bytes)) && ib_write(w, bytes, sizeof(bytes));
    }
    if (b->type == DUCKDB_TYPE_INTERVAL) {
        duckdb_interval x = ((duckdb_interval *)b->data)[i];
        uint64_t hi = ((uint64_t)x.months << 32) + x.days - (x.micros < 0);
        return ib_write_u64(w, x.micros) && ib_write_u64(w, hi);
    }
    if (width(b->type) == 16) {
        ib_wide pair;
        memcpy(&pair, (char *)b->data + i * sizeof(pair), sizeof(pair));
        if (b->type == DUCKDB_TYPE_UHUGEINT) pair.hi ^= UINT64_C(1) << 63;
        return ib_write_u64(w, pair.lo) && ib_write_u64(w, pair.hi);
    }
    if (coarse(b->type)) {
        int64_t micros;
        return timestamp_result(b, i, &micros) && ib_write_u64(w, micros);
    }
    return ib_write_u64(w, get_word(b, i)) && (b->type != DUCKDB_TYPE_UBIGINT || ib_write_u64(w, 0));
}

/* The extension may have copied duckdb_string_t directly from its input.
   Copy live bytes before destroying either vector. One release frees every
   column and slice, even if a later slice fails. */
static char *output_bytes(ib_call *call, size_t n) {
    allocation *head = call->owner;
    if (n > VECTOR_LIMIT || sizeof(allocation) + n > VECTOR_LIMIT - (head ? head->total : 0)) {
        ib_duck_error("DuckDB result batch exceeds memory limit");
        return NULL;
    }
    allocation *a = allocate_bytes(head, n);
    if (!a) return NULL;
    call->owner = a;
    call->release = free_bytes;
    return a->bytes;
}

static bool store_strings(ib_call *call, buffer *b, ib_string *dst, idx_t start, idx_t count) {
    duckdb_string_t *src = (duckdb_string_t *)b->data + start;
    size_t total = 0;
    for (idx_t i = 0; i < count; ++i) {
        if (!is_valid(b->valid, start + i)) continue;
        uint32_t n = string_length(src[i]);
        if (!string_data(src + i) || n > SIZE_MAX - total) return fail("invalid DuckDB output string");
        total += n;
    }
    char *p = output_bytes(call, total ? total : 1);
    if (!p) return false;
    for (idx_t i = 0; i < count; ++i) {
        if (!is_valid(b->valid, start + i)) continue;
        uint32_t n = string_length(src[i]);
        dst[i] = (ib_string){p, n};
        if (n) memcpy(p, string_data(src + i), n);
        p += n;
    }
    return true;
}

static bool store_nested(ib_call *call, buffer *b, ib_vector *out, idx_t start, idx_t offset, idx_t count) {
    ib_writer w = {0};
    bool ok = true;
    for (idx_t i = 0; i < count; ++i) {
        idx_t row = offset + i;
        if (!out->valid[row]) continue;
        w.size = 0;
        if (!pack(&w, b, start + i, false)) {
            ok = fail("could not pack DuckDB nested output");
            break;
        }
        char *p = output_bytes(call, w.size);
        if (!p) { ok = false; break; }
        memcpy(p, w.data, w.size);
        ((ib_string *)out->data)[row] = (ib_string){p, w.size};
    }
    free(w.data);
    return ok;
}

static bool store_column(ib_call *call, buffer *b, ib_vector *out, idx_t start, idx_t offset, idx_t count,
                         bool strict) {
    if (start > b->capacity || count > b->capacity - start || offset > call->count || count > call->count - offset)
        return fail("DuckDB function returned wrong vector size");
    for (idx_t i = 0; i < count; ++i) {
        out->valid[offset + i] = is_valid(b->valid, start + i);
        if (strict && b->children)
            for (idx_t j = 0; j < call->argc; ++j)
                if (!call->args[j].valid[offset + i]) out->valid[offset + i] = 0;
    }
    if (b->children) return store_nested(call, b, out, start, offset, count);
    if (variable(b->type)) return store_strings(call, b, (ib_string *)out->data + offset, start, count);
    bool decimal = ib_duck_type_id(b->logical) == DUCKDB_TYPE_DECIMAL;
    if (width(b->type) == 8 && !decimal && !coarse(b->type)) {
        if (count) memcpy((int64_t *)out->data + offset, (int64_t *)b->data + start, count * 8);
        return true;
    }
    char *bytes = b->type == DUCKDB_TYPE_UUID ? output_bytes(call, 16 * count) : NULL;
    if (b->type == DUCKDB_TYPE_UUID && !bytes) return false;
    for (idx_t i = 0; i < count; ++i) {
        idx_t row = offset + i, src = start + i;
        if (!out->valid[row]) continue;
        if (b->type == DUCKDB_TYPE_UUID) {
            get_uuid(b, src, (uint8_t *)bytes + 16 * i);
            ((ib_string *)out->data)[row] = (ib_string){bytes + 16 * i, 16};
        } else if (b->type == DUCKDB_TYPE_INTERVAL) {
            duckdb_interval x = ((duckdb_interval *)b->data)[src];
            ((ib_interval *)out->data)[row] = (ib_interval){x.micros, x.days, x.months};
        } else if (width(b->type) == 16) {
            memcpy((char *)out->data + row * 16, (char *)b->data + src * 16, 16);
        } else if (decimal) {
            uint64_t x = get_word(b, src);
            ((ib_wide *)out->data)[row] = (ib_wide){x, (int64_t)x < 0 ? UINT64_MAX : 0};
        } else if (coarse(b->type)) {
            if (!timestamp_result(b, src, (int64_t *)out->data + row)) return false;
        } else ((int64_t *)out->data)[row] = get_number(b, src);
    }
    return !ib_duck_failed();
}

int32_t ib_duck_store_slice(ib_call *call, idx_t offset, idx_t count, duckdb_vector out) {
    buffer *b = out->internal_ptr;
    ib_duck_function *fn = call->user;
    if (!ib_duck_equal(b->logical, fn->result)) return fail("DuckDB function returned wrong vector type");
    bool strict = fn->desc.kind == IB_SCALAR && !(fn->desc.flags & IB_CALLED_ON_NULL);
    return store_column(call, b, call->out, 0, offset, count, strict);
}

duckdb_data_chunk ib_duck_table_chunk(duckdb_logical_type *types, idx_t count) {
    if (!count || count > 1024) return NULL;
    size_t bytes = 0;
    for (idx_t i = 0; i < count; ++i)
        if (!types[i] || !measure(types[i], vector_size(), true, &bytes)) return NULL;
    return create_chunk(types, count);
}

int32_t ib_duck_store_chunk(ib_call *call, duckdb_data_chunk handle, idx_t offset, idx_t count) {
    chunk *c = (chunk *)handle;
    if (!c || offset > c->rows || count > c->rows - offset) return fail("invalid DuckDB table slice");
    for (idx_t i = 0; i < c->columns; ++i)
        if (!store_column(call, c->args[i]->internal_ptr, &call->out[i], offset, 0, count, false)) return 0;
    return 1;
}

void ib_duck_vectors_api(duckdb_ext_api_v1 *api) {
    api->duckdb_vector_size = vector_size;
    api->duckdb_string_is_inlined = string_inlined;
    api->duckdb_string_t_length = string_length;
    api->duckdb_string_t_data = string_data;
    api->duckdb_create_data_chunk = create_chunk;
    api->duckdb_destroy_data_chunk = destroy_chunk;
    api->duckdb_data_chunk_reset = reset_chunk;
    api->duckdb_data_chunk_get_column_count = chunk_columns;
    api->duckdb_data_chunk_get_vector = chunk_vector;
    api->duckdb_data_chunk_get_size = ib_duck_chunk_size;
    api->duckdb_data_chunk_set_size = set_rows;
    api->duckdb_vector_get_column_type = vector_type;
    api->duckdb_vector_get_data = vector_data;
    api->duckdb_vector_get_validity = vector_validity;
    api->duckdb_vector_ensure_validity_writable = ensure_writable;
    api->duckdb_vector_assign_string_element = assign;
    api->duckdb_vector_assign_string_element_len = assign_len;
    api->duckdb_validity_row_is_valid = is_valid;
    api->duckdb_validity_set_row_validity = set_validity;
    api->duckdb_validity_set_row_invalid = set_invalid;
    api->duckdb_validity_set_row_valid = set_valid;
    api->duckdb_array_vector_get_child = array_child;
    api->duckdb_list_vector_get_child = list_child;
    api->duckdb_list_vector_get_size = list_size;
    api->duckdb_list_vector_set_size = set_list_size;
    api->duckdb_list_vector_reserve = list_reserve;
    api->duckdb_struct_vector_get_child = struct_child;
    api->duckdb_create_vector = create_vector;
    api->duckdb_destroy_vector = destroy_vector;
    api->duckdb_slice_vector = slice_vector;
    api->duckdb_vector_reference_value = reference_value;
    api->duckdb_vector_reference_vector = reference_vector;
    api->duckdb_create_selection_vector = create_selection;
    api->duckdb_destroy_selection_vector = destroy_selection;
    api->duckdb_selection_vector_get_data_ptr = selection_data;
    api->duckdb_vector_copy_sel = copy_selection;
    api->duckdb_unsafe_vector_assign_string_element_len = assign_unchecked;
}
