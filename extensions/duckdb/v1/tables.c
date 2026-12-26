#define _POSIX_C_SOURCE 200809L
#include "bridge.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
    void *data;
    duckdb_delete_callback_t destroy;
} payload;

static void replace(payload *slot, void *data, duckdb_delete_callback_t destroy) {
    if (slot->data && slot->data != data && slot->destroy) slot->destroy(slot->data);
    *slot = (payload){data, destroy};
}

/* The output registry belongs to a single bind, independent of the input
   signature. Keep the current chunk through any number of short reads. */
typedef struct {
    ib_duck_function *fn;
    ib_registry registry;
    ib_field columns[1024];
    idx_t count;
    payload bind, global, local;
    duckdb_data_chunk chunk;
    idx_t offset;
} scan;

static void release_scan(void *owner) {
    scan *s = owner;
    if (!s) return;
    ib_duck_free_chunk(s->chunk);
    replace(&s->local, NULL, NULL);
    replace(&s->global, NULL, NULL);
    replace(&s->bind, NULL, NULL);
    for (idx_t i = 0; i < s->count; ++i) free((void *)s->columns[i].name);
    ib_registry_clear(&s->registry);
    free(s);
}

typedef struct {
    scan *s;
    const ib_vector *args;
    uint64_t present;
} binding;

static scan *bound(duckdb_bind_info info) {
    return ((binding *)info->internal_ptr)->s;
}

static void *bind_get_extra_info(duckdb_bind_info info) {
    return bound(info)->fn->extra;
}

static void bind_add_result_column(duckdb_bind_info info, const char *name, duckdb_logical_type type) {
    scan *s = bound(info);
    if (ib_duck_failed()) return;
    if (s->count >= 1024) {
        ib_duck_error("too many DuckDB table result columns");
        return;
    }
    size_t length = name ? strnlen(name, 4096) : 0;
    if (!length || length == 4096 || !ib_duck_utf8(name, length)) {
        ib_duck_error("invalid DuckDB table result column name");
        return;
    }
    uint64_t tag = ib_duck_exact_tag(&s->registry, type);
    if (!tag) {
        ib_duck_error("unsupported DuckDB table result type");
        return;
    }
    char *copy = strdup(name);
    if (!copy) ib_duck_error("out of memory copying DuckDB table result column name");
    else s->columns[s->count++] = (ib_field){copy, tag};
}

static idx_t table_function_bind_get_result_column_count(duckdb_bind_info info) {
    return bound(info)->count;
}

static const char *table_function_bind_get_result_column_name(duckdb_bind_info info, idx_t i) {
    scan *s = bound(info);
    return i < s->count ? s->columns[i].name : NULL;
}

static duckdb_logical_type table_function_bind_get_result_column_type(duckdb_bind_info info, idx_t i) {
    scan *s = bound(info);
    return i < s->count ? ib_duck_logical(&s->registry, s->columns[i].type) : NULL;
}

static idx_t bind_get_parameter_count(duckdb_bind_info info) {
    const ib_dynamic_table *table = bound(info)->fn->desc.user;
    return table->positional;
}

static duckdb_value parameter(binding *b, idx_t i) {
    ib_duck_function *fn = b->s->fn;
    duckdb_value value = ib_duck_value(fn->registry, &b->args[i], fn->args[i]);
    if (!value) ib_duck_error("could not convert DuckDB table argument");
    return value;
}

static duckdb_value bind_get_parameter(duckdb_bind_info info, idx_t i) {
    return i < bind_get_parameter_count(info) ? parameter(info->internal_ptr, i) : NULL;
}

static duckdb_value bind_get_named_parameter(duckdb_bind_info info, const char *name) {
    binding *b = info->internal_ptr;
    const ib_function *fn = &b->s->fn->desc;
    const ib_dynamic_table *table = fn->user;
    for (idx_t i = table->positional; name && i < fn->argc; ++i) {
        if ((b->present & (UINT64_C(1) << i)) && !strcasecmp(name, table->names[i]))
            return parameter(b, i);
    }
    return NULL;
}

static void bind_set_bind_data(duckdb_bind_info info, void *data, duckdb_delete_callback_t destroy) {
    replace(&bound(info)->bind, data, destroy);
}

static void bind_set_cardinality(duckdb_bind_info info, idx_t rows, bool exact) {
    // Cardinality is a planning hint. EOF is always an empty data chunk.
    (void)info;
    (void)rows;
    (void)exact;
}

static void bind_set_error(duckdb_bind_info info, const char *error) {
    (void)info;
    ib_duck_error(error);
}

typedef struct {
    scan *s;
    payload *slot;
} initialization;

static scan *initializing(duckdb_init_info info) {
    return ((initialization *)info->internal_ptr)->s;
}

static void *init_get_extra_info(duckdb_init_info info) {
    return initializing(info)->fn->extra;
}

static void *init_get_bind_data(duckdb_init_info info) {
    return initializing(info)->bind.data;
}

static void init_set_init_data(duckdb_init_info info, void *data, duckdb_delete_callback_t destroy) {
    initialization *init = info->internal_ptr;
    replace(init->slot, data, destroy);
}

static idx_t init_get_column_count(duckdb_init_info info) {
    return initializing(info)->count;
}

static idx_t init_get_column_index(duckdb_init_info info, idx_t i) {
    // Request all columns in schema order.
    return i < initializing(info)->count ? i : (idx_t)-1;
}

static void init_set_max_threads(duckdb_init_info info, idx_t count) {
    // Each scan uses one worker, including when the extension allows more.
    (void)info;
    (void)count;
}

static void init_set_error(duckdb_init_info info, const char *error) {
    (void)info;
    ib_duck_error(error);
}

static void *function_get_extra_info(duckdb_function_info info) {
    return ((scan *)info->internal_ptr)->fn->extra;
}

static void *function_get_bind_data(duckdb_function_info info) {
    return ((scan *)info->internal_ptr)->bind.data;
}

static void *function_get_init_data(duckdb_function_info info) {
    return ((scan *)info->internal_ptr)->global.data;
}

static void *function_get_local_init_data(duckdb_function_info info) {
    return ((scan *)info->internal_ptr)->local.data;
}

static void function_set_error(duckdb_function_info info, const char *error) {
    (void)info;
    ib_duck_error(error);
}

static scan *bind_table(ib_call *call) {
    scan *s = calloc(1, sizeof(*s));
    if (!s) {
        ib_duck_error("out of memory binding DuckDB table");
        return NULL;
    }
    s->fn = call->user;
    binding args = {s, call->args, *(const uint64_t *)call->other};
    struct _duckdb_bind_info info = {&args};
    s->fn->table_bind(&info);
    if (!s->count) ib_duck_error("DuckDB table bind produced no result columns");
    if (ib_duck_failed()) {
        release_scan(s);
        return NULL;
    }
    *(ib_table_schema *)call->out = (ib_table_schema){
        s->count, s->columns, s->registry.count, s->registry.count ? s->registry.types : NULL
    };
    return s;
}

static int32_t describe_table(ib_call *call) {
    char *previous = ib_duck_enter(call->error);
    call->owner = bind_table(call);
    call->release = release_scan;
    return ib_duck_leave(previous);
}

static int32_t open_table(ib_call *call) {
    char *previous = ib_duck_enter(call->error);
    scan *s = bind_table(call);
    if (s) {
        initialization init = {s, &s->global};
        struct _duckdb_init_info info = {&init};
        s->fn->table_init(&info);
        if (s->fn->table_local_init && !ib_duck_failed()) {
            init.slot = &s->local;
            s->fn->table_local_init(&info);
        }
        if (ib_duck_failed()) release_scan(s);
        else *(scan **)call->state = s;
    }
    return ib_duck_leave(previous);
}

static int32_t next_table(ib_call *call) {
    char *previous = ib_duck_enter(call->error);
    scan *s = *(scan **)call->state;
    if (!s->chunk || s->offset == ib_duck_chunk_size(s->chunk)) {
        ib_duck_free_chunk(s->chunk);
        s->chunk = ib_duck_table_chunk(&s->registry, s->columns, s->count);
        s->offset = 0;
        if (!s->chunk) ib_duck_error("could not create DuckDB table chunk");
        else if (!ib_duck_failed()) {
            struct _duckdb_function_info info = {s};
            s->fn->table_scan(&info, s->chunk);
        }
    }
    if (!ib_duck_failed()) {
        idx_t rows = ib_duck_chunk_size(s->chunk) - s->offset;
        if (rows > call->count) rows = call->count;
        if (rows && !ib_duck_store_chunk(call, s->chunk, s->offset, rows))
            ib_duck_error("could not store DuckDB table rows");
        s->offset += rows;
        call->count = rows;
    }
    return ib_duck_leave(previous);
}

static int32_t close_table(ib_call *call) {
    char *previous = ib_duck_enter(call->error);
    release_scan(*(scan **)call->state);
    return ib_duck_leave(previous);
}

void ib_duck_table_prepare(ib_duck_function *fn) {
    fn->desc.flags = IB_DYNAMIC_SCHEMA;
    fn->desc.scalar = describe_table;
    fn->desc.state_size = sizeof(scan *);
    fn->desc.init = open_table;
    fn->desc.update = next_table;
    fn->desc.destroy = close_table;
}

void ib_duck_table_api(duckdb_ext_api_v1 *api) {
#define INSTALL(name) api->duckdb_##name = name
    INSTALL(bind_get_extra_info);
    INSTALL(bind_add_result_column);
    INSTALL(table_function_bind_get_result_column_count);
    INSTALL(table_function_bind_get_result_column_name);
    INSTALL(table_function_bind_get_result_column_type);
    INSTALL(bind_get_parameter_count);
    INSTALL(bind_get_parameter);
    INSTALL(bind_get_named_parameter);
    INSTALL(bind_set_bind_data);
    INSTALL(bind_set_cardinality);
    INSTALL(bind_set_error);
    INSTALL(init_get_extra_info);
    INSTALL(init_get_bind_data);
    INSTALL(init_set_init_data);
    INSTALL(init_get_column_count);
    INSTALL(init_get_column_index);
    INSTALL(init_set_max_threads);
    INSTALL(init_set_error);
    INSTALL(function_get_extra_info);
    INSTALL(function_get_bind_data);
    INSTALL(function_get_init_data);
    INSTALL(function_get_local_init_data);
    INSTALL(function_set_error);
#undef INSTALL
}
