#include "bridge.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* A vector can outlive the chunk it references. Keep its data, writable
   validity mask and all out-of-line strings under the same reference count. */
typedef struct allocation {
    struct allocation *next;
    char bytes[];
} allocation;

typedef struct {
    size_t refs;
    duckdb_type type;
    idx_t capacity;
    void *data;
    allocation *strings;
    char *alias;
    uint64_t *valid;
    uint64_t mask[];
} buffer;

typedef struct {
    struct _duckdb_data_chunk handle;
    idx_t columns, rows, capacity;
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
    else a->next = head;
    return a;
}

static bool variable(duckdb_type type) {
    return type == DUCKDB_TYPE_VARCHAR || type == DUCKDB_TYPE_BLOB;
}

static size_t width(duckdb_type type) {
    switch (type) {
    case DUCKDB_TYPE_BOOLEAN: case DUCKDB_TYPE_TINYINT: case DUCKDB_TYPE_UTINYINT: return 1;
    case DUCKDB_TYPE_SMALLINT: case DUCKDB_TYPE_USMALLINT: return 2;
    case DUCKDB_TYPE_INTEGER: case DUCKDB_TYPE_UINTEGER: case DUCKDB_TYPE_FLOAT: return 4;
    case DUCKDB_TYPE_BIGINT: case DUCKDB_TYPE_UBIGINT: case DUCKDB_TYPE_DOUBLE: return 8;
    case DUCKDB_TYPE_VARCHAR: case DUCKDB_TYPE_BLOB: return sizeof(duckdb_string_t);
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

static buffer *new_buffer(duckdb_type type, idx_t capacity) {
    size_t stride = width(type);
    if (!stride || capacity > SIZE_MAX / stride) {
        ib_duck_error("unsupported DuckDB vector type or capacity");
        return NULL;
    }
    if (!capacity) capacity = 1;
    buffer *b = calloc(1, sizeof(*b) + mask_bytes(capacity));
    if (!b || !(b->data = calloc(capacity, stride))) {
        free(b);
        ib_duck_error("out of memory creating DuckDB vector");
        return NULL;
    }
    b->refs = 1;
    b->type = type;
    b->capacity = capacity;
    return b;
}

static void release_buffer(buffer *b) {
    if (--b->refs) return;
    free_bytes(b->strings);
    free(b->alias);
    free(b->data);
    free(b);
}

static duckdb_vector new_vector(duckdb_type type, idx_t capacity) {
    duckdb_vector v = malloc(sizeof(*v));
    if (!v) {
        ib_duck_error("out of memory creating DuckDB vector handle");
        return NULL;
    }
    v->internal_ptr = new_buffer(type, capacity);
    if (v->internal_ptr) return v;
    free(v);
    return NULL;
}

static duckdb_vector create_vector(duckdb_logical_type type, idx_t capacity) {
    duckdb_vector v = new_vector(ib_duck_type_id(type), capacity);
    if (v) ((buffer *)v->internal_ptr)->alias = ib_duck_alias(type);
    return v;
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
    b->refs++;
    release_buffer(dst->internal_ptr);
    dst->internal_ptr = b;
}

static duckdb_logical_type vector_type(duckdb_vector v) {
    if (!v) return NULL;
    buffer *b = v->internal_ptr;
    duckdb_logical_type type = ib_duck_type(b->type);
    if (b->alias) ib_duck_set_alias(type, b->alias);
    return type;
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
    free(c);
}

static duckdb_data_chunk create_chunk(duckdb_logical_type *types, idx_t columns) {
    if (columns && !types) return NULL;
    chunk *c = new_chunk(columns, vector_size());
    if (!c) return NULL;
    for (idx_t i = 0; i < columns; ++i) {
        c->args[i] = create_vector(types[i], c->capacity);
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

static buffer *like_buffer(buffer *src, idx_t count) {
    buffer *dst = new_buffer(src->type, count);
    if (dst && src->alias) {
        dst->alias = malloc(strlen(src->alias) + 1);
        if (!dst->alias) {
            ib_duck_error("out of memory copying DuckDB vector alias");
            release_buffer(dst);
            return NULL;
        }
        strcpy(dst->alias, src->alias);
    }
    return dst;
}

static void reset_chunk(duckdb_data_chunk handle) {
    chunk *c = (chunk *)handle;
    if (!c) return;
    c->rows = 0;
    for (idx_t i = 0; i < c->columns; ++i) {
        buffer *b = c->args[i]->internal_ptr;
        if (b->refs > 1 || b->capacity < c->capacity) {
            buffer *fresh = like_buffer(b, c->capacity);
            if (!fresh) return;
            c->args[i]->internal_ptr = fresh;
            release_buffer(b);
        } else {
            free_bytes(b->strings);
            b->strings = NULL;
            b->valid = NULL;
            if (variable(b->type)) memset(b->data, 0, b->capacity * width(b->type));
        }
    }
}

static idx_t chunk_columns(duckdb_data_chunk c) { return c ? ((chunk *)c)->columns : 0; }
static idx_t chunk_rows(duckdb_data_chunk c) { return c ? ((chunk *)c)->rows : 0; }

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
        allocation *a = allocate_bytes(b->strings, n);
        if (!a) return false;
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

/* Materialize constants and selections as flat vectors. Data accessors can
   then expose the physical layout directly for every callback. */
static void reference_value(duckdb_vector v, duckdb_value value) {
    if (!v || !value) return;
    buffer *old = v->internal_ptr;
    // A referenced constant can supply the entire output of a scalar.
    buffer *b = like_buffer(old, old->capacity < vector_size() ? vector_size() : old->capacity);
    if (!b) return;
    if (ib_duck_is_null(value)) {
        memset(writable_mask(b), 0, mask_bytes(b->capacity));
    } else {
        ib_string s;
        bool text = variable(b->type);
        if (!ib_duck_read_value(value, b->type, text ? (void *)&s : b->data)) {
            ib_duck_error("DuckDB value does not match vector type");
            release_buffer(b);
            return;
        }
        if (text && !write_string(b, 0, s.data, s.size, false)) {
            release_buffer(b);
            return;
        }
        size_t stride = width(b->type);
        for (idx_t i = 1; i < b->capacity; ++i)
            memcpy((char *)b->data + i * stride, b->data, stride);
    }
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

static bool copy_rows(buffer *src, buffer *dst, selection *sel, idx_t count, idx_t start, idx_t pos) {
    if (src->type != dst->type || start > count || (sel && count > sel->count) ||
        pos > dst->capacity || count - start > dst->capacity - pos)
        return fail("invalid DuckDB vector copy");
    size_t stride = width(src->type);
    for (idx_t i = start; i < count; ++i, ++pos) {
        idx_t row = sel ? sel->rows[i] : i;
        if (row >= src->capacity) return fail("DuckDB selection index out of range");
        if (!is_valid(src->valid, row)) {
            set_invalid(writable_mask(dst), pos);
            continue;
        }
        if (dst->valid) set_valid(dst->valid, pos);
        if (variable(src->type)) {
            duckdb_string_t *s = (duckdb_string_t *)src->data + row;
            if (!write_string(dst, pos, string_data(s), string_length(*s), false)) return false;
        } else {
            memcpy((char *)dst->data + pos * stride, (char *)src->data + row * stride, stride);
        }
    }
    return true;
}

static void copy_selection(duckdb_vector from, duckdb_vector to, duckdb_selection_vector sel,
                           idx_t count, idx_t start, idx_t pos) {
    if (!from || !to) return;
    buffer *src = from->internal_ptr, *dst = to->internal_ptr;
    if (src != dst) {
        copy_rows(src, dst, (selection *)sel, count, start, pos);
        return;
    }
    /* The destination may overlap later source rows. */
    buffer *tmp = new_buffer(src->type, src->capacity);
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
    buffer *dst = like_buffer(src, count);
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

static bool import_column(buffer *b, const ib_vector *in, idx_t offset, idx_t count) {
    if (ib_duck_map(b->type) != in->type) return fail("DuckDB input type mismatch");
    const ib_string *strings = in->data;
    const int64_t *slots = in->data;
    bool wide = width(b->type) == sizeof(int64_t);
    if (wide && count) memcpy(b->data, slots + offset, count * sizeof(int64_t));
    for (idx_t i = 0; i < count; ++i) {
        idx_t row = offset + i;
        if (!in->valid[row]) {
            set_invalid(writable_mask(b), i);
        } else if (variable(b->type)) {
            if (!write_string(b, i, strings[row].data, strings[row].size, false)) return false;
        } else if (!wide && !put_number(b, i, slots[row])) return false;
    }
    return true;
}

int32_t ib_duck_input_slice(ib_call *call, idx_t offset, idx_t count, duckdb_data_chunk *out) {
    ib_duck_function *fn = call->user;
    *out = NULL;
    if (offset > call->count || count > call->count - offset || count > vector_size() ||
        call->argc != fn->desc.argc || call->argc > IB_MAX_ARGS) return fail("invalid DuckDB input batch");
    chunk *c = new_chunk(call->argc, count);
    if (!c) return 0;
    c->rows = count;
    for (idx_t i = 0; i < c->columns; ++i) {
        c->args[i] = new_vector(fn->args[i], count);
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
    if (count > vector_size() || count > call->count || ib_duck_map(fn->result) != call->out->type)
        return fail("invalid DuckDB output batch");
    *out = new_vector(fn->result, count);
    return *out != NULL;
}

static int64_t get_number(buffer *b, idx_t i) {
    switch (b->type) {
    case DUCKDB_TYPE_BOOLEAN: /* Preserve noncanonical bytes for the host's BOOLEAN check. */
    case DUCKDB_TYPE_UTINYINT: return ((uint8_t *)b->data)[i];
    case DUCKDB_TYPE_TINYINT: return ((int8_t *)b->data)[i];
    case DUCKDB_TYPE_SMALLINT: return ((int16_t *)b->data)[i];
    case DUCKDB_TYPE_USMALLINT: return ((uint16_t *)b->data)[i];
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

/* The extension may have copied duckdb_string_t directly from its input.
   Pack all live bytes before destroying either vector. One release frees the
   whole call, including earlier batches when a later batch fails. */
static int32_t store_strings(ib_call *call, buffer *b, idx_t offset, idx_t count) {
    duckdb_string_t *src = b->data;
    ib_string *dst = call->out->data;
    size_t total = 0;
    for (idx_t i = 0; i < count; ++i) {
        if (!is_valid(b->valid, i)) continue;
        uint32_t n = string_length(src[i]);
        if (!string_data(src + i) || n > SIZE_MAX - total) return fail("invalid DuckDB output string");
        total += n;
    }
    allocation *a = allocate_bytes(call->owner, total ? total : 1);
    if (!a) return 0;
    call->owner = a;
    call->release = free_bytes;
    char *p = a->bytes;
    for (idx_t i = 0; i < count; ++i) {
        call->out->valid[offset + i] = is_valid(b->valid, i);
        if (!call->out->valid[offset + i]) continue;
        uint32_t n = string_length(src[i]);
        dst[offset + i] = (ib_string){p, n};
        if (n) memcpy(p, string_data(src + i), n);
        p += n;
    }
    return 1;
}

int32_t ib_duck_store_slice(ib_call *call, idx_t offset, idx_t count, duckdb_vector out) {
    buffer *b = out->internal_ptr;
    ib_duck_function *fn = call->user;
    if (offset > call->count || count > call->count - offset || count > b->capacity || b->type != fn->result)
        return fail("DuckDB function returned wrong vector size or type");
    if (variable(b->type)) return store_strings(call, b, offset, count);
    int64_t *slots = call->out->data;
    bool wide = width(b->type) == sizeof(int64_t);
    if (wide && count) memcpy(slots + offset, b->data, count * sizeof(int64_t));
    for (idx_t i = 0; i < count; ++i) {
        call->out->valid[offset + i] = is_valid(b->valid, i);
        if (!wide && call->out->valid[offset + i]) slots[offset + i] = get_number(b, i);
    }
    return !ib_duck_failed();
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
    api->duckdb_data_chunk_get_size = chunk_rows;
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
