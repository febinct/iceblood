#include "vectors.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* All incoming batches are flat. A vector reference shares its source's data,
   validity and arena, but retains its own logical cardinality. */
typedef struct allocation {
    struct allocation *next;
    uint8_t bytes[];
} allocation;

typedef struct {
    struct _duckdb_v2_arena arena;
    size_t refs;
    uint64_t type;
    idx_t capacity;
    void *data;
    uint64_t *valid;
} buffer;

typedef struct {
    struct _duckdb_v2_vector handle;
    idx_t count;
} vector;

typedef struct {
    struct _duckdb_v2_data_chunk handle;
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

static size_t width(uint64_t type) {
    switch (type) {
    case IB_BOOL: return sizeof(bool);
    case IB_INTEGER: return sizeof(int32_t);
    case IB_BIGINT: case IB_DOUBLE: case IB_UBIGINT: return sizeof(uint64_t);
    case IB_VARCHAR: case IB_BLOB: return sizeof(duckdb_v2_bytes);
    default: return 0;
    }
}

static bool variable(uint64_t type) {
    return type == IB_VARCHAR || type == IB_BLOB;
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
    clear_arena(b);
    free(b->data);
    free(b->valid);
    free(b);
}

static bool reserve(buffer *b, idx_t n) {
    if (n <= b->capacity) return true;
    size_t stride = width(b->type);
    if (!stride || n > SIZE_MAX / stride) return false;
    void *data = calloc((size_t)n, stride);
    uint64_t *valid = malloc(mask_size(n));
    if (!data || !valid) {
        free(data);
        free(valid);
        return false;
    }
    memset(valid, 0xff, mask_size(n));
    if (b->capacity) {
        memcpy(data, b->data, b->capacity * stride);
        memcpy(valid, b->valid, mask_size(b->capacity));
    }
    free(b->data);
    free(b->valid);
    b->data = data;
    b->valid = valid;
    b->capacity = n;
    return true;
}

static buffer *new_buffer(uint64_t type, idx_t capacity) {
    buffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->type = type;
    b->refs = 1;
    if (!reserve(b, capacity ? capacity : 1)) {
        free(b);
        return NULL;
    }
    return b;
}

static duckdb_v2_vector_handle new_vector(uint64_t type, idx_t capacity, idx_t count) {
    vector *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->handle.internal_ptr = new_buffer(type, capacity);
    if (!v->handle.internal_ptr) {
        free(v);
        return NULL;
    }
    v->count = count;
    return &v->handle;
}

void ib_duck_free_vector(duckdb_v2_vector_handle v) {
    if (!v) return;
    release_buffer(v->internal_ptr);
    free(v);
}

static chunk *new_chunk(idx_t columns, idx_t rows) {
    if (columns > (SIZE_MAX - sizeof(chunk)) / sizeof(duckdb_v2_vector_handle)) return NULL;
    chunk *c = calloc(1, sizeof(*c) + columns * sizeof(*c->args));
    if (c) {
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
    return c && index < c->columns ? c->args[index] : NULL;
}

static const char *bytes_data(const duckdb_v2_bytes *s) {
    return s->value.inlined.length <= DUCKDB_V2_BYTES_INLINE_LENGTH
        ? s->value.inlined.inlined : s->value.pointer.ptr;
}

static bool put_bytes(buffer *b, idx_t row, const char *data, uint64_t size) {
    if (size > UINT32_MAX || (size && !data)) return false;
    duckdb_v2_bytes *s = (duckdb_v2_bytes *)b->data + row;
    if (size <= DUCKDB_V2_BYTES_INLINE_LENGTH) {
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

static bool utf8(const char *data, idx_t n) {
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
    if (!text || !utf8(text->ptr, text->len)) return invalid(err, "invalid UTF-8");
    return DUCKDB_V2_ERROR_NONE;
}

/* DuckDB packs validity bits and stores BOOL and INTEGER at their physical
   widths. Iceblood gives each fixed-width value one 64-bit slot. */
static bool import_column(buffer *b, const ib_vector *in, idx_t n) {
    const uint64_t *slots = in->data;
    const ib_string *strings = in->data;
    if (!variable(b->type) && width(b->type) == sizeof(uint64_t) && n)
        memcpy(b->data, in->data, n * sizeof(uint64_t));
    for (idx_t i = 0; i < n; i++) {
        if (!in->valid[i]) {
            invalidate(b, i);
        } else if (b->type == IB_BOOL) {
            ((bool *)b->data)[i] = slots[i] != 0;
        } else if (b->type == IB_INTEGER) {
            ((int32_t *)b->data)[i] = (int32_t)slots[i];
        } else if (variable(b->type)) {
            if (!put_bytes(b, i, strings[i].data, strings[i].size)) return false;
        }
    }
    return true;
}

static int32_t fail(ib_call *call, const char *message) {
    snprintf(call->error, IB_ERROR_SIZE, "%s", message);
    return 0;
}

int32_t ib_duck_input(ib_call *call, duckdb_v2_data_chunk_handle *out) {
    *out = NULL;
    chunk *c = new_chunk(call->argc, call->count);
    if (!c) return fail(call, "out of memory creating input chunk");
    for (idx_t i = 0; i < c->columns; i++) {
        c->args[i] = new_vector(call->args[i].type, call->count, call->count);
        if (!c->args[i] || !import_column(c->args[i]->internal_ptr, &call->args[i], call->count)) {
            ib_duck_free_chunk(&c->handle);
            return fail(call, "cannot materialize DuckDB input vector");
        }
    }
    *out = &c->handle;
    return 1;
}

int32_t ib_duck_output(ib_call *call, duckdb_v2_vector_handle *out) {
    *out = new_vector(call->out->type, call->count, call->count);
    if (!*out) return fail(call, "cannot allocate DuckDB output vector");
    return 1;
}

/* An output can reference input, arena or inline bytes. Pack all live strings
   into one allocation that survives callback return and the vector teardown. */
static int32_t export_strings(ib_call *call, const buffer *b) {
    const duckdb_v2_bytes *src = b->data;
    ib_string *dst = call->out->data;
    size_t total = 0;
    for (idx_t i = 0; i < call->count; i++) {
        if (!present(b, i)) continue;
        uint32_t n = src[i].value.inlined.length;
        const char *p = bytes_data(&src[i]);
        if (!p || n > SIZE_MAX - total) return fail(call, "invalid DuckDB byte string");
        if (b->type == IB_VARCHAR && !utf8(p, n)) return fail(call, "invalid UTF-8 in DuckDB VARCHAR");
        total += n;
    }
    char *p = malloc(total ? total : 1);
    if (!p) return fail(call, "out of memory copying DuckDB output");
    call->owner = p;
    call->release = free;
    for (idx_t i = 0; i < call->count; i++) {
        call->out->valid[i] = present(b, i);
        if (!call->out->valid[i]) continue;
        uint32_t n = src[i].value.inlined.length;
        dst[i] = (ib_string){p, n};
        if (n) memcpy(p, bytes_data(&src[i]), n);
        p += n;
    }
    return 1;
}

int32_t ib_duck_store(ib_call *call, duckdb_v2_vector_handle out) {
    const buffer *b = out->internal_ptr;
    if (((vector *)out)->count != call->count || b->type != call->out->type)
        return fail(call, "DuckDB function returned wrong vector size or type");
    if (variable(b->type)) return export_strings(call, b);
    uint64_t *slots = call->out->data;
    if (width(b->type) == sizeof(uint64_t) && call->count)
        memcpy(slots, b->data, call->count * sizeof(uint64_t));
    for (idx_t i = 0; i < call->count; i++) {
        call->out->valid[i] = present(b, i);
        if (!call->out->valid[i]) continue;
        /* Read the raw byte so the host can reject noncanonical BOOLEAN values. */
        if (b->type == IB_BOOL) slots[i] = ((unsigned char *)b->data)[i];
        if (b->type == IB_INTEGER) slots[i] = (uint64_t)(int64_t)((int32_t *)b->data)[i];
    }
    return 1;
}

static DUCKDB_V2_ERROR vector_view(duckdb_v2_vector_handle v, duckdb_v2_vector_view *view, error_slot err) {
    if (!v || !view) return invalid(err, "vector and view required");
    buffer *b = v->internal_ptr;
    *view = (duckdb_v2_vector_view){b->data, b->valid, NULL, ((vector *)v)->count};
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_data(duckdb_v2_vector_handle v, void **data, error_slot err) {
    if (!v || !data) return invalid(err, "vector and data result required");
    *data = ((buffer *)v->internal_ptr)->data;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_validity(duckdb_v2_vector_handle v, uint64_t **valid, error_slot err) {
    if (!v || !valid) return invalid(err, "vector and validity result required");
    *valid = ((buffer *)v->internal_ptr)->valid;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_null(duckdb_v2_vector_handle v, idx_t row, error_slot err) {
    if (!v || row >= ((vector *)v)->count) return invalid(err, "vector row out of range");
    invalidate(v->internal_ptr, row);
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_type(duckdb_v2_vector_handle v, duckdb_v2_logical_type_handle *out, error_slot err) {
    if (!v || !out) return invalid(err, "vector and logical type result required");
    *out = ib_duck_type(((buffer *)v->internal_ptr)->type);
    if (!*out) return invalid(err, "unsupported vector logical type");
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
    *size = ((vector *)v)->count;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR set_size(duckdb_v2_vector_handle v, idx_t size, error_slot err) {
    if (!v) return invalid(err, "vector required");
    if (!reserve(v->internal_ptr, size)) return no_memory(err, "cannot resize vector");
    ((vector *)v)->count = size;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_arena(duckdb_v2_vector_handle v, duckdb_v2_arena_handle *arena, error_slot err) {
    if (!v || !arena) return invalid(err, "vector and arena result required");
    buffer *b = v->internal_ptr;
    if (!variable(b->type)) return invalid(err, "arena requires VARCHAR or BLOB");
    *arena = &b->arena;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_children(duckdb_v2_vector_handle v, idx_t *n, error_slot err) {
    if (!v || !n) return invalid(err, "vector and child count required");
    *n = 0;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR vector_child(duckdb_v2_vector_handle v, idx_t i, duckdb_v2_vector_handle *out, error_slot err) {
    (void)v;
    (void)i;
    (void)out;
    return invalid(err, "primitive vector has no children");
}

static DUCKDB_V2_ERROR reference(duckdb_v2_vector_handle v, duckdb_v2_vector_handle src, error_slot err) {
    if (!v || !src) return invalid(err, "two vectors required");
    buffer *b = src->internal_ptr;
    if (b->type != ((buffer *)v->internal_ptr)->type)
        return invalid(err, "cannot reference a vector of a different type");
    b->refs++;
    release_buffer(v->internal_ptr);
    v->internal_ptr = b;
    ((vector *)v)->count = ((vector *)src)->count;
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
    *n = c->columns ? ((vector *)c->args[0])->count : c->rows;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_capacity(duckdb_v2_data_chunk_handle handle, idx_t *n, error_slot err) {
    chunk *c = (chunk *)handle;
    if (!c || !n) return invalid(err, "chunk and capacity required");
    *n = c->rows;
    for (idx_t i = 0; i < c->columns; i++) {
        buffer *b = c->args[i]->internal_ptr;
        if (!i || b->capacity < *n) *n = b->capacity;
    }
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_columns(duckdb_v2_data_chunk_handle handle, idx_t *n, error_slot err) {
    if (!handle || !n) return invalid(err, "chunk and vector count required");
    *n = ((chunk *)handle)->columns;
    return DUCKDB_V2_ERROR_NONE;
}

/* A scratch chunk must fit a full callback batch (exec.BATCH). */
enum { CHUNK_CAPACITY = 4096 };

static DUCKDB_V2_ERROR chunk_create(duckdb_v2_factory_handle factory, const duckdb_v2_logical_type_handle *types,
                                    idx_t n, duckdb_v2_data_chunk_handle *out, error_slot err) {
    if (!factory || !types || !n || !out) return invalid(err, "factory, types and chunk result required");
    chunk *c = new_chunk(n, 0);
    if (!c) return no_memory(err, "cannot allocate chunk");
    for (idx_t i = 0; i < n; i++) {
        uint64_t type = types[i] ? ib_duck_type_id(types[i]) : 0;
        c->args[i] = new_vector(type, CHUNK_CAPACITY, 0);
        if (!c->args[i]) {
            ib_duck_free_chunk(&c->handle);
            return width(type) ? no_memory(err, "cannot allocate vector") : invalid(err, "unsupported chunk type");
        }
    }
    *out = &c->handle;
    return DUCKDB_V2_ERROR_NONE;
}

static bool copy_column(duckdb_v2_vector_handle target, duckdb_v2_vector_handle source) {
    buffer *src = source->internal_ptr;
    buffer *dst = target->internal_ptr;
    idx_t n = ((vector *)source)->count;
    memcpy(dst->valid, src->valid, mask_size(n));
    if (!variable(src->type)) {
        memcpy(dst->data, src->data, width(src->type) * n);
    } else {
        duckdb_v2_bytes *strings = src->data;
        for (idx_t i = 0; i < n; i++) {
            if (!present(src, i)) continue;
            if (!put_bytes(dst, i, bytes_data(&strings[i]), strings[i].value.inlined.length)) return false;
        }
    }
    return true;
}

static DUCKDB_V2_ERROR chunk_copy(duckdb_v2_factory_handle factory, duckdb_v2_data_chunk_handle handle,
                                  duckdb_v2_data_chunk_handle *out, error_slot err) {
    chunk *src = (chunk *)handle;
    if (!factory || !src || !out) return invalid(err, "factory, chunk and copy result required");
    chunk *c = new_chunk(src->columns, src->rows);
    if (!c) return no_memory(err, "cannot allocate chunk copy");
    for (idx_t i = 0; i < c->columns; i++) {
        buffer *b = src->args[i]->internal_ptr;
        idx_t capacity = b->capacity < CHUNK_CAPACITY ? CHUNK_CAPACITY : b->capacity;
        c->args[i] = new_vector(b->type, capacity, ((vector *)src->args[i])->count);
        if (!c->args[i] || !copy_column(c->args[i], src->args[i])) {
            ib_duck_free_chunk(&c->handle);
            return no_memory(err, "cannot copy vector");
        }
    }
    *out = &c->handle;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_clear(duckdb_v2_data_chunk_handle handle, error_slot err) {
    chunk *c = (chunk *)handle;
    if (!c) return invalid(err, "chunk required");
    for (idx_t i = 0; i < c->columns; i++) {
        buffer *b = c->args[i]->internal_ptr;
        if (b->refs > 1 || b->capacity < CHUNK_CAPACITY) {
            /* Borrowed handles survive clear. A reference to a short input
               may also have reduced the storage below the default capacity. */
            idx_t capacity = b->capacity < CHUNK_CAPACITY ? CHUNK_CAPACITY : b->capacity;
            buffer *empty = new_buffer(b->type, capacity);
            if (!empty) return no_memory(err, "cannot detach referenced vector");
            c->args[i]->internal_ptr = empty;
            release_buffer(b);
        } else {
            clear_arena(b);
            memset(b->valid, 0xff, mask_size(b->capacity));
            memset(b->data, 0, b->capacity * width(b->type));
        }
        ((vector *)c->args[i])->count = 0;
    }
    c->rows = 0;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR chunk_destroy(duckdb_v2_data_chunk_handle *handle) {
    if (handle) {
        ib_duck_free_chunk(*handle);
        *handle = NULL;
    }
    return DUCKDB_V2_ERROR_NONE;
}

typedef struct {
    ib_duck_function *fn;
    duckdb_v2_data_chunk_handle args;
    duckdb_v2_vector_handle result;
} scalar_call;

typedef duckdb_v2_scalar_function_exec_info_handle exec_info;

static DUCKDB_V2_ERROR exec_user(exec_info info, void **data, error_slot err) {
    if (!info || !data) return invalid(err, "scalar info and user data result required");
    *data = ((scalar_call *)info->internal_ptr)->fn->user.ptr;
    return DUCKDB_V2_ERROR_NONE;
}

/* Functions with bind or worker-local init callbacks are refused at registration. */
static DUCKDB_V2_ERROR exec_no_data(exec_info info, void **data, error_slot err) {
    if (!info || !data) return invalid(err, "scalar info and data result required");
    *data = NULL;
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
    if (fixed) *fixed = ctx->fn->desc.argc;
    if (variadic) *variadic = 0;
    if (named) *named = 0;
    if (kwargs) *kwargs = 0;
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
    scalar_call ctx = {.fn = call->user};
    if (!ib_duck_input(call, &ctx.args)) return 0;
    if (!ib_duck_output(call, &ctx.result)) {
        ib_duck_free_chunk(ctx.args);
        return 0;
    }
    struct _duckdb_v2_scalar_function_exec_info info = {&ctx};
    ib_duck_error_slot slot = {0};
    duckdb_v2_error_info_handle error = ib_duck_begin(&slot);
    ctx.fn->exec(&info, ctx.fn->context, &error);
    int32_t ok = ib_duck_finish(call, &error) && ib_duck_store(call, ctx.result);
    ib_duck_free_vector(ctx.result);
    ib_duck_free_chunk(ctx.args);
    return ok;
}

void ib_duck_vectors_api(duckdb_ext_api_v2 *api) {
    api->duckdb_v2_arena_allocate = arena_allocate;
    api->duckdb_v2_validate_utf8 = validate_utf8;
    api->duckdb_v2_data_chunk_create = chunk_create;
    api->duckdb_v2_data_chunk_destroy = chunk_destroy;
    api->duckdb_v2_data_chunk_copy = chunk_copy;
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
    api->duckdb_v2_vector_reference = reference;
    api->duckdb_v2_vector_set_null = vector_null;
    api->duckdb_v2_vector_set_size = set_size;
    api->duckdb_v2_scalar_function_exec_get_arg = exec_arg;
    api->duckdb_v2_scalar_function_exec_get_arg_count = exec_arg_count;
    api->duckdb_v2_scalar_function_exec_get_bind_data = exec_no_data;
    api->duckdb_v2_scalar_function_exec_get_init_data = exec_no_data;
    api->duckdb_v2_scalar_function_exec_get_result = exec_result;
    api->duckdb_v2_scalar_function_exec_get_row_count = exec_count;
    api->duckdb_v2_scalar_function_exec_get_user_data = exec_user;
}
