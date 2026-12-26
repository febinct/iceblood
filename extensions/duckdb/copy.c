// C v2 COPY functions. Each statement has a single reader or writer. A
// writer buffers an ordered batch and flushes it before preparing the next.
#include "copy.h"
#include "types.h"
#include "vectors.h"

#include <stdio.h>

#define OK DUCKDB_V2_ERROR_NONE
typedef duckdb_v2_copy_function_handle copy_handle;
typedef duckdb_v2_data_chunk_handle chunk_handle;
typedef duckdb_v2_column_data_collection_handle collection_handle;

static DUCKDB_V2_ERROR invalid(error_handle *err, const char *message) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, message);
}

static DUCKDB_V2_ERROR no_memory(error_handle *err) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate DuckDB COPY state");
}

static void release(duckdb_v2_opaque *data) {
    duckdb_v2_opaque old = *data;
    *data = (duckdb_v2_opaque){0};
    if (old.destroy) old.destroy(old.ptr);
}

static DUCKDB_V2_ERROR take(duckdb_v2_opaque *dest, duckdb_v2_opaque *src, error_handle *err) {
    if (!dest || !src) return ib_duck_error(err, "invalid DuckDB COPY state");
    release(dest);
    *dest = *src;
    *src = (duckdb_v2_opaque){0};
    return OK;
}

// Collections can be taken by an extension, scanned more than once, or
// combined before scanning. Keep no references to the host's input vectors.
typedef struct {
    struct _duckdb_v2_column_data_collection handle;
    factory_handle factory;
    idx_t count, rows, size, capacity, generation;
    chunk_handle *chunks;
    type_handle types[];
} collection;

static DUCKDB_V2_ERROR collection_create(factory_handle factory, const type_handle *types, idx_t count,
                                         collection_handle *out, error_handle *err) {
    if (!factory || !out || !types || !count || count > 1024) return invalid(err, "invalid collection schema");
    for (idx_t i = 0; i < count; ++i)
        if (!types[i]) return invalid(err, "missing collection type");
    collection *c = calloc(1, sizeof(*c) + count * sizeof(type_handle));
    if (!c) return no_memory(err);
    c->handle.internal_ptr = c;
    c->factory = factory;
    c->count = count;
    for (idx_t i = 0; i < count; ++i) c->types[i] = &ib_retain(ib_logical(types[i]))->handle;
    *out = &c->handle;
    return OK;
}

static DUCKDB_V2_ERROR collection_clear(collection_handle h, error_handle *err) {
    collection *c = h ? h->internal_ptr : NULL;
    if (!c) return invalid(err, "missing collection");
    for (idx_t i = 0; i < c->size; ++i) ib_duck_free_chunk(c->chunks[i]);
    c->rows = c->size = 0;
    ++c->generation;
    return OK;
}

static DUCKDB_V2_ERROR collection_reset(collection_handle h, error_handle *err) {
    DUCKDB_V2_ERROR status = collection_clear(h, err);
    if (status) return status;
    collection *c = h->internal_ptr;
    free(c->chunks);
    c->chunks = NULL;
    c->capacity = 0;
    return OK;
}

static DUCKDB_V2_ERROR collection_destroy(collection_handle *h) {
    if (h && *h) {
        collection *c = (*h)->internal_ptr;
        collection_reset(*h, NULL);
        for (idx_t i = 0; i < c->count; ++i) ib_release(ib_logical(c->types[i]));
        free(c);
        *h = NULL;
    }
    return OK;
}

static bool reserve(collection *c, idx_t count, idx_t rows) {
    if (count > SIZE_MAX / sizeof(chunk_handle) - c->size || rows > UINT64_MAX - c->rows) return false;
    if (c->size + count <= c->capacity) return true;
    idx_t n = c->size + count;
    if (n < 8) n = 8;
    if (n < 2 * c->capacity && c->capacity <= SIZE_MAX / sizeof(chunk_handle) / 2) n = 2 * c->capacity;
    chunk_handle *chunks = realloc(c->chunks, n * sizeof(*chunks));
    if (!chunks) return false;
    c->chunks = chunks;
    c->capacity = n;
    return true;
}

static DUCKDB_V2_ERROR collection_combine(collection_handle dst, collection_handle *src, error_handle *err) {
    collection *a = dst ? dst->internal_ptr : NULL;
    collection *b = src && *src ? (*src)->internal_ptr : NULL;
    if (!a || !b || a == b || a->factory != b->factory || a->count != b->count)
        return invalid(err, "incompatible DuckDB collections");
    for (idx_t i = 0; i < a->count; ++i)
        if (!ib_same_type(ib_logical(a->types[i]), ib_logical(b->types[i])))
            return invalid(err, "incompatible DuckDB collection types");
    if (!reserve(a, b->size, b->rows)) return no_memory(err);
    if (b->size) memcpy(a->chunks + a->size, b->chunks, b->size * sizeof(chunk_handle));
    a->size += b->size;
    a->rows += b->rows;
    b->size = 0;
    return collection_destroy(src);
}

static DUCKDB_V2_ERROR collection_row_count(collection_handle h, idx_t *out, error_handle *err) {
    if (!h || !out) return invalid(err, "collection and row count output required");
    *out = ((collection *)h->internal_ptr)->rows;
    return OK;
}

typedef struct {
    collection *owner;
    idx_t generation;
    atomic_size_t next;
} collection_state;

#define COLLECTION_STATE(kind) \
    static DUCKDB_V2_ERROR collection_##kind##_state_create(collection_handle h, \
            duckdb_v2_column_data_collection_##kind##_state_handle *out, error_handle *err) { \
        collection *c = h ? h->internal_ptr : NULL; \
        if (!c || !out) return invalid(err, "collection and state output required"); \
        struct { struct _duckdb_v2_column_data_collection_##kind##_state handle; collection_state state; } \
            *s = calloc(1, sizeof(*s)); \
        if (!s) return no_memory(err); \
        s->handle.internal_ptr = &s->state; \
        s->state.owner = c; \
        s->state.generation = c->generation; \
        atomic_init(&s->state.next, 0); \
        *out = &s->handle; \
        return OK; \
    } \
    static DUCKDB_V2_ERROR collection_##kind##_state_destroy(duckdb_v2_column_data_collection_##kind##_state_handle *s) { \
        if (s) { free(*s); *s = NULL; } \
        return OK; \
    }
COLLECTION_STATE(shared_scan)
COLLECTION_STATE(worker_scan)
COLLECTION_STATE(append)

static bool valid(const collection *c, const collection_state *s) {
    return c && s && s->owner == c && s->generation == c->generation;
}

static DUCKDB_V2_ERROR collection_append(collection_handle h, duckdb_v2_column_data_collection_append_state_handle state,
                                         chunk_handle chunk, error_handle *err) {
    collection *c = h ? h->internal_ptr : NULL;
    if (!state || !valid(c, state->internal_ptr) || !ib_duck_chunk_matches(chunk, c->types, c->count))
        return invalid(err, "invalid collection append state or chunk");
    idx_t n = ib_duck_chunk_size(chunk);
    if (!n) return OK;
    if (!reserve(c, 1, n)) return no_memory(err);
    DUCKDB_V2_ERROR status = ib_duck_chunk_copy(c->factory, chunk, &c->chunks[c->size], err);
    if (status) return status;
    c->rows += n;
    ++c->size;
    return OK;
}

static DUCKDB_V2_ERROR collection_scan(collection_handle h,
                                       duckdb_v2_column_data_collection_shared_scan_state_handle shared,
                                       duckdb_v2_column_data_collection_worker_scan_state_handle worker,
                                       chunk_handle chunk, bool *produced, error_handle *err) {
    collection *c = h ? h->internal_ptr : NULL;
    collection_state *s = shared ? shared->internal_ptr : NULL;
    if (!valid(c, s) || !worker || !valid(c, worker->internal_ptr) || !produced ||
        !ib_duck_chunk_matches(chunk, c->types, c->count))
        return invalid(err, "invalid collection scan state or chunk");
    size_t index = atomic_fetch_add(&s->next, 1);
    *produced = index < c->size;
    return ib_duck_scan_chunk(*produced ? c->chunks[index] : NULL, chunk, err);
}

#define COPY_CALLBACKS(X) \
    X(to, bind) X(to, batch_size) X(to, init) X(to, batch) X(to, flush) X(to, finalize) X(to, statistics) \
    X(from, bind) X(from, init_global) X(from, init_local) X(from, exec) X(from, progress)

struct ib_duck_copy {
    struct _duckdb_v2_copy_function handle;
    ib_duck_copy *next;
    factory_handle factory;
    duckdb_v2_context_handle context;
    char *name, *extension;
    duckdb_v2_opaque user;
    bool registered;
#define CALLBACK(dir, phase) duckdb_v2_copy_##dir##_##phase##_callback_fn dir##_##phase;
    COPY_CALLBACKS(CALLBACK)
};

static DUCKDB_V2_ERROR copy_create(factory_handle factory, copy_handle *out, error_handle *err) {
    ib_duck_copy **head = ib_duck_copy_list(factory ? factory->internal_ptr : NULL);
    if (!head || !out) return ib_duck_error(err, "COPY functions require a loading extension");
    ib_duck_copy *c = calloc(1, sizeof(*c));
    if (!c) return no_memory(err);
    c->factory = factory;
    c->handle.internal_ptr = c;
    c->next = *head;
    *head = c;
    *out = &c->handle;
    return OK;
}

static DUCKDB_V2_ERROR copy_destroy(copy_handle *handle) {
    if (handle && *handle) {
        ib_duck_copy *c = (*handle)->internal_ptr;
        *handle = NULL;
        if (c && !c->registered) release(&c->user);
    }
    return OK;
}

void ib_duck_copy_release(ib_duck_copy *copies) {
    for (ib_duck_copy *c = copies; c; c = c->next) release(&c->user);
}

void ib_duck_copy_destroy(ib_duck_copy *copies) {
    while (copies) {
        ib_duck_copy *c = copies;
        copies = c->next;
        free(c->name);
        free(c->extension);
        free(c);
    }
}

static ib_duck_copy *builder(copy_handle handle) {
    ib_duck_copy *c = handle ? handle->internal_ptr : NULL;
    return c && !c->registered ? c : NULL;
}

static DUCKDB_V2_ERROR set_string(char **dest, const duckdb_v2_str *value, error_handle *err) {
    if (!dest || !value || value->len >= 4096 || !ib_duck_utf8(value->ptr, value->len) ||
        (value->len && memchr(value->ptr, 0, value->len)))
        return invalid(err, "invalid COPY identifier");
    char *s = malloc(value->len + 1);
    if (!s) return no_memory(err);
    if (value->len) memcpy(s, value->ptr, value->len);
    s[value->len] = 0;
    free(*dest);
    *dest = s;
    return OK;
}

static DUCKDB_V2_ERROR set_name(copy_handle h, const duckdb_v2_str *name, error_handle *err) {
    ib_duck_copy *c = builder(h);
    return set_string(c ? &c->name : NULL, name, err);
}

static DUCKDB_V2_ERROR set_extension(copy_handle h, const duckdb_v2_str *ext, error_handle *err) {
    ib_duck_copy *c = builder(h);
    if (ext && ext->len && ext->ptr && ext->ptr[0] == '.') return invalid(err, "COPY extension has a leading dot");
    return set_string(c ? &c->extension : NULL, ext, err);
}

static DUCKDB_V2_ERROR set_user(copy_handle h, duckdb_v2_opaque *data, error_handle *err) {
    ib_duck_copy *c = builder(h);
    return take(c ? &c->user : NULL, data, err);
}

#define SET_CALLBACK(dir, phase) \
    static DUCKDB_V2_ERROR set_##dir##_##phase(copy_handle h, duckdb_v2_copy_##dir##_##phase##_callback_fn callback, error_handle *err) { \
        ib_duck_copy *c = builder(h); \
        if (!c) return ib_duck_error(err, "invalid or registered COPY function"); \
        c->dir##_##phase = callback; \
        return OK; \
    }
COPY_CALLBACKS(SET_CALLBACK)

static duckdb_v2_str string(const char *s) {
    return (duckdb_v2_str){s, strlen(s)};
}

static DUCKDB_V2_ERROR register_copy(duckdb_v2_extension_handle module, copy_handle h, error_handle *err) {
    ib_duck_copy **head = ib_duck_copy_list(module);
    ib_duck_copy *c = builder(h);
    if (!head || !c || c->factory->internal_ptr != module || !c->name || !*c->name)
        return invalid(err, "invalid COPY registration");
    bool to = c->to_bind || c->to_batch_size || c->to_init || c->to_batch || c->to_flush ||
              c->to_finalize || c->to_statistics;
    bool from = c->from_bind || c->from_init_global || c->from_init_local || c->from_exec || c->from_progress;
    if (!to && !from) return invalid(err, "COPY requires at least one direction");
    if (to && (!c->to_batch || !c->to_flush)) return invalid(err, "COPY TO requires batch and flush callbacks");
    if (from && (!c->from_bind || !c->from_exec)) return invalid(err, "COPY FROM requires bind and exec callbacks");
    for (ib_duck_copy *other = *head; other; other = other->next)
        if (other->registered && ib_duck_same_identifier(string(c->name), string(other->name)))
            return invalid(err, "duplicate COPY format");
    c->registered = true;
    return OK;
}

typedef struct {
    ib_duck_copy *function;
    const ib_copy *input; // init only
    bool from;
    duckdb_v2_opaque bind, global, local, batch;
    ib_registry registry;
    idx_t count;
    logical *types[1024];
    ib_field columns[1024];
    chunk_handle chunk;
    idx_t offset, target;
    collection_handle pending;
} statement;

#define BIND_GETTERS(X, dir) \
    X(dir##_bind, user_data, void *, s->function->user.ptr) \
    X(dir##_bind, column_count, idx_t, s->count) \
    X(dir##_bind, option_count, idx_t, s->input->option_count) \
    X(dir##_bind, file_path, duckdb_v2_str, string(s->input->path))
#define COMMON_GETTERS(X, phase) \
    X(phase, user_data, void *, s->function->user.ptr) \
    X(phase, bind_data, void *, s->bind.ptr)
#define WRITER_GETTERS(X, phase) \
    COMMON_GETTERS(X, phase) \
    X(phase, init_data, void *, s->global.ptr)
#define READER_GETTERS(X, phase) \
    COMMON_GETTERS(X, phase) \
    X(phase, global_state, void *, s->global.ptr)
#define GETTERS(X) \
    BIND_GETTERS(X, to) \
    BIND_GETTERS(X, from) \
    COMMON_GETTERS(X, to_batch_size) \
    COMMON_GETTERS(X, to_init) \
    X(to_init, file_path, duckdb_v2_str, string(s->input->path)) \
    WRITER_GETTERS(X, to_batch) \
    WRITER_GETTERS(X, to_flush) \
    X(to_flush, batch_data, void *, s->batch.ptr) \
    WRITER_GETTERS(X, to_finalize) \
    COMMON_GETTERS(X, from_init_global) \
    READER_GETTERS(X, from_init_local) \
    READER_GETTERS(X, from_exec) \
    X(from_exec, local_state, void *, s->local.ptr) \
    X(from_exec, output_chunk, chunk_handle, s->chunk)

#define GETTER(phase, name, type, expr) \
    static DUCKDB_V2_ERROR phase##_get_##name(duckdb_v2_copy_##phase##_info_handle info, type *out, error_handle *err) { \
        statement *s = info ? info->internal_ptr : NULL; \
        if (!s || !out) return invalid(err, "invalid COPY " #phase " " #name); \
        *out = (expr); \
        return OK; \
    }
GETTERS(GETTER)

#define BIND_LOOKUPS(X, dir) \
    X(dir, column_name, duckdb_v2_identifier_t, s->count, string(s->input->schema.columns[i].name), true) \
    X(dir, column_type, type_handle, s->count, &ib_retain(s->types[i])->handle, true) \
    X(dir, option_name, duckdb_v2_identifier_t, s->input->option_count, string(s->input->options[i].name), true) \
    X(dir, option_value, value_handle, s->input->option_count, option_value(s, i), *out)
#define LOOKUP(dir, name, type, count, expr, success) \
    static DUCKDB_V2_ERROR dir##_bind_get_##name(duckdb_v2_copy_##dir##_bind_info_handle info, idx_t i, \
                                                  type *out, error_handle *err) { \
        statement *s = info ? info->internal_ptr : NULL; \
        if (!s || !out || i >= (count)) return invalid(err, "invalid COPY " #name " index"); \
        *out = (expr); \
        return (success) ? OK : no_memory(err); \
    }

static value_handle option_value(statement *s, idx_t i) {
    const ib_vector *v = &s->input->values[i];
    logical *type = ib_logical(ib_duck_type(&s->registry, v->type));
    value_handle out = type ? ib_duck_value(type, v) : NULL;
    ib_release(type);
    return out;
}
BIND_LOOKUPS(LOOKUP, to)
BIND_LOOKUPS(LOOKUP, from)

#define SETTERS(X) \
    X(to_bind, bind_data, bind) \
    X(to_init, init_data, global) \
    X(to_batch, batch_data, batch) \
    X(from_bind, bind_data, bind) \
    X(from_init_global, global_state, global) \
    X(from_init_local, local_state, local)
#define SETTER(phase, name, field) \
    static DUCKDB_V2_ERROR phase##_set_##name(duckdb_v2_copy_##phase##_info_handle info, \
                                              duckdb_v2_opaque *data, error_handle *err) { \
        statement *s = info ? info->internal_ptr : NULL; \
        return take(s ? &s->field : NULL, data, err); \
    }
SETTERS(SETTER)

static DUCKDB_V2_ERROR take_input(duckdb_v2_copy_to_batch_info_handle info, collection_handle *out, error_handle *err) {
    statement *s = info ? info->internal_ptr : NULL;
    if (!s || !out || !s->pending) return invalid(err, "missing or already taken COPY batch");
    *out = s->pending;
    s->pending = NULL;
    return OK;
}

static DUCKDB_V2_ERROR set_target(duckdb_v2_copy_to_batch_size_info_handle info, idx_t rows, error_handle *err) {
    statement *s = info ? info->internal_ptr : NULL;
    if (!s || !rows) return invalid(err, "COPY batch size must be positive");
    s->target = rows;
    return OK;
}

// The host runs a single reader and never stops at a cardinality estimate.
static DUCKDB_V2_ERROR set_threads(duckdb_v2_copy_from_init_global_info_handle info, idx_t n, error_handle *err) {
    return info && n ? OK : invalid(err, "invalid COPY thread limit");
}

static DUCKDB_V2_ERROR set_cardinality(duckdb_v2_copy_from_bind_info_handle info, idx_t n, bool exact, error_handle *err) {
    (void)n;
    (void)exact;
    return info ? OK : invalid(err, "invalid COPY cardinality");
}

static void close_statement(statement *s) {
    collection_destroy(&s->pending);
    ib_duck_free_chunk(s->chunk);
    release(&s->batch);
    release(&s->local);
    release(&s->global);
    release(&s->bind);
    for (idx_t i = 0; i < s->count; ++i) ib_release(s->types[i]);
    ib_registry_clear(&s->registry);
    free(s);
}

#define RUN(phase) do { \
    if (s->function->phase) { \
        struct _duckdb_v2_copy_##phase##_info info = {s}; \
        ib_duck_error_slot slot = {0}; \
        error_handle err = ib_duck_begin(&slot); \
        s->function->phase(&info, s->function->context, &err); \
        if (!ib_duck_finish(call, &err)) return 0; \
    } \
} while (0)

static int32_t fail(ib_call *call, const char *message) {
    snprintf(call->error, IB_ERROR_SIZE, "%s", message);
    return 0;
}

static int32_t bind(ib_call *call, statement *s) {
    const ib_table_schema *schema = &s->input->schema;
    if (!schema->count || schema->count > 1024 || schema->type_count > 1024)
        return fail(call, "unsupported DuckDB COPY schema");
    ib_registry view = {.count = schema->type_count};
    if (view.count) memcpy(view.types, schema->types, view.count * sizeof(*view.types));
    // The host borrows all fields only for init. Re-intern the shapes so
    // later chunks do not retain any borrowed names or nested field arrays.
    s->count = schema->count;
    for (idx_t i = 0; i < s->count; ++i) {
        type_handle t = ib_duck_type(&view, schema->columns[i].type);
        s->types[i] = ib_logical(t);
        if (!t || !(s->columns[i].type = ib_duck_type_id(&s->registry, t)))
            return fail(call, "unsupported DuckDB COPY column type");
    }
    if (s->from) {
        RUN(from_bind);
        RUN(from_init_global);
        RUN(from_init_local);
    } else {
        RUN(to_bind);
        RUN(to_batch_size);
        RUN(to_init);
    }
    s->input = NULL;
    return 1;
}

static int32_t init(ib_call *call) {
    const ib_copy *input = call->other;
    ib_duck_copy *fn = call->user;
    if (input->from && !fn->from_exec) return fail(call, "format does not implement COPY FROM");
    if (!input->from && !fn->to_batch) return fail(call, "format does not implement COPY TO");
    statement *s = calloc(1, sizeof(*s));
    if (!s) return fail(call, "cannot allocate DuckDB COPY statement");
    s->function = fn;
    s->from = input->from;
    s->input = input;
    s->target = 2048;
    if (!bind(call, s)) {
        close_statement(s);
        return 0;
    }
    *(statement **)call->state = s;
    return 1;
}

static int32_t read_rows(ib_call *call, statement *s) {
    if (!s->chunk || s->offset == ib_duck_chunk_size(s->chunk)) {
        ib_duck_free_chunk(s->chunk);
        s->offset = 0;
        if (!ib_duck_table_chunk(call, &s->registry, s->columns, s->types, s->count, &s->chunk)) return 0;
        RUN(from_exec);
    }
    idx_t remaining = ib_duck_chunk_size(s->chunk) - s->offset;
    if (call->count > remaining) call->count = remaining;
    if (call->count && !ib_duck_table_store(call, s->chunk, s->offset)) return 0;
    s->offset += call->count;
    return 1;
}

static int32_t flush(ib_call *call, statement *s) {
    if (!s->pending) return 1;
    RUN(to_batch);
    collection_destroy(&s->pending);
    RUN(to_flush);
    release(&s->batch);
    return 1;
}

static int32_t update(ib_call *call) {
    statement *s = *(statement **)call->state;
    if (s->from) return read_rows(call, s);
    if (s->count != call->argc) return fail(call, "DuckDB COPY column count changed");
    for (idx_t offset = 0; offset < call->count;) {
        if (!s->pending) {
            type_handle types[1024];
            for (idx_t i = 0; i < s->count; ++i) types[i] = &s->types[i]->handle;
            if (collection_create(s->function->factory, types, s->count, &s->pending, NULL))
                return fail(call, "cannot allocate DuckDB COPY collection");
        }
        collection *c = s->pending->internal_ptr;
        idx_t n = call->count - offset;
        if (n > s->target - c->rows) n = s->target - c->rows;
        if (n > 2048) n = 2048;
        if (!reserve(c, 1, n)) return fail(call, "cannot allocate DuckDB COPY batch");
        if (!ib_duck_copy_chunk(call, &s->registry, s->columns, s->types, offset, n, &c->chunks[c->size])) return 0;
        ++c->size;
        c->rows += n;
        offset += n;
        if (c->rows == s->target && !flush(call, s)) return 0;
    }
    return 1;
}

static int32_t finalize(ib_call *call) {
    statement *s = *(statement **)call->state;
    if (!s->from) {
        if (!flush(call, s)) return 0;
        RUN(to_finalize);
    }
    return 1;
}

static int32_t destroy(ib_call *call) {
    close_statement(*(statement **)call->state);
    return 1;
}

size_t ib_duck_copy_functions(ib_duck_copy *copies, duckdb_v2_context_handle context, ib_function *out) {
    size_t count = 0;
    for (ib_duck_copy *c = copies; c; c = c->next) {
        if (!c->registered) continue;
        c->context = context;
        if (out) out[count] = (ib_function){.kind = IB_COPY, .name = c->name, .user = c,
                                            .state_size = sizeof(statement *), .init = init, .update = update,
                                            .finalize = finalize, .destroy = destroy};
        ++count;
    }
    return count;
}

void ib_duck_copy_api(duckdb_ext_api_v2 *api) {
    api->duckdb_v2_copy_function_create = copy_create;
    api->duckdb_v2_copy_function_destroy = copy_destroy;
    api->duckdb_v2_copy_function_set_name = set_name;
    api->duckdb_v2_copy_function_set_file_extension = set_extension;
    api->duckdb_v2_copy_function_set_user_data = set_user;
    api->duckdb_v2_extension_register_copy_function = register_copy;
    // Statistics and progress callbacks are only invoked on request.
    // The host does not request RETURN_STATS or progress for COPY.
#define INSTALL_CALLBACK(dir, phase) api->duckdb_v2_copy_##dir##_set_##phase##_callback = set_##dir##_##phase;
    COPY_CALLBACKS(INSTALL_CALLBACK)
#define INSTALL_GETTER(phase, name, type, expr) api->duckdb_v2_copy_##phase##_get_##name = phase##_get_##name;
    GETTERS(INSTALL_GETTER)
#define INSTALL_LOOKUP(dir, name, type, count, expr, success) api->duckdb_v2_copy_##dir##_bind_get_##name = dir##_bind_get_##name;
    BIND_LOOKUPS(INSTALL_LOOKUP, to)
    BIND_LOOKUPS(INSTALL_LOOKUP, from)
#define INSTALL_SETTER(phase, name, field) api->duckdb_v2_copy_##phase##_set_##name = phase##_set_##name;
    SETTERS(INSTALL_SETTER)
    api->duckdb_v2_copy_from_bind_set_cardinality = set_cardinality;
    api->duckdb_v2_copy_from_init_global_set_max_threads = set_threads;
    api->duckdb_v2_copy_to_batch_size_set_target = set_target;
    api->duckdb_v2_copy_to_batch_take_input = take_input;
#define COLLECTION(name) api->duckdb_v2_column_data_collection_##name = collection_##name
    COLLECTION(create);
    COLLECTION(reset);
    COLLECTION(clear);
    COLLECTION(destroy);
    COLLECTION(combine);
    COLLECTION(row_count);
    COLLECTION(append_state_create);
    COLLECTION(append_state_destroy);
    COLLECTION(append);
    COLLECTION(shared_scan_state_create);
    COLLECTION(shared_scan_state_destroy);
    COLLECTION(worker_scan_state_create);
    COLLECTION(worker_scan_state_destroy);
    COLLECTION(scan);
}
