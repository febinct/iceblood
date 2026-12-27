#define _POSIX_C_SOURCE 200809L
#include "copy.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
    void *data;
    duckdb_delete_callback_t destroy;
} owned;

static void replace(owned *slot, void *data, duckdb_delete_callback_t destroy) {
    if (slot->data && slot->data != data && slot->destroy) slot->destroy(slot->data);
    *slot = (owned){data, destroy};
}

/* Registration freezes the definition. Keep builders linked until destroyed
   so a failed entrypoint also releases any unfinished definitions. */
typedef struct copy_function {
    struct _duckdb_copy_function handle;
    struct copy_function *next, **prev;
    ib_duck_copies *owner;
    ib_duck_config *config;
    bool registered;
    char *name;
    owned extra;
    ib_duck_function *reader;
    duckdb_copy_function_bind_t bind;
    duckdb_copy_function_global_init_t global_init;
    duckdb_copy_function_sink_t sink;
    duckdb_copy_function_finalize_t finalize;
} copy_function;

static duckdb_copy_function create_copy_function(void) {
    ib_duck_copies *list = ib_duck_loading_copies(NULL);
    copy_function *f = list ? calloc(1, sizeof(*f)) : NULL;
    if (!f) {
        ib_duck_error("could not create DuckDB COPY function");
        return NULL;
    }
    f->owner = list;
    f->config = ib_duck_loading_config(NULL);
    f->handle.internal_ptr = f;
    f->prev = &list->first;
    f->next = list->first;
    if (f->next) f->next->prev = &f->next;
    list->first = f;
    return &f->handle;
}

static void release_function(copy_function *f) {
    *f->prev = f->next;
    if (f->next) f->next->prev = f->prev;
    replace(&f->extra, NULL, NULL);
    ib_duck_release_table(f->reader);
    free(f->name);
    free(f);
}

void ib_duck_copies_close(ib_duck_copies *copies) {
    while (copies->first) release_function(copies->first);
}

static void destroy_copy_function(duckdb_copy_function *handle) {
    if (!handle || !*handle) return;
    copy_function *f = (*handle)->internal_ptr;
    *handle = NULL;
    if (!f->registered) release_function(f);
}

static copy_function *builder(duckdb_copy_function handle) {
    copy_function *f = handle ? handle->internal_ptr : NULL;
    if (f && f->registered) {
        ib_duck_error("cannot change a registered DuckDB COPY function");
        return NULL;
    }
    return f;
}

static void set_name(duckdb_copy_function handle, const char *name) {
    copy_function *f = builder(handle);
    if (!f || !name) return;
    free(f->name);
    f->name = strdup(name);
    if (!f->name) ib_duck_error("out of memory copying DuckDB COPY format");
}

static void set_extra_info(duckdb_copy_function handle, void *extra, duckdb_delete_callback_t destroy) {
    copy_function *f = builder(handle);
    if (f) replace(&f->extra, extra, destroy);
}

static void set_copy_from_function(duckdb_copy_function handle, duckdb_table_function table) {
    copy_function *f = builder(handle);
    if (!f || !table) return;
    ib_duck_function *reader = ib_duck_copy_table(table);
    if (!reader) {
        ib_duck_error("invalid DuckDB COPY FROM table function");
        return;
    }
    ib_duck_release_table(f->reader);
    f->reader = reader;
}

static duckdb_state register_copy_function(duckdb_connection con, duckdb_copy_function handle) {
    copy_function *f = handle ? handle->internal_ptr : NULL;
    if (!con || !f || f->owner != ib_duck_loading_copies(con) || !f->name || !*f->name ||
        (!f->sink && !f->reader) || f->registered) return DuckDBError;
    for (copy_function *other = f->owner->first; other; other = other->next)
        if (other->registered && !strcasecmp(other->name, f->name)) return DuckDBError;
    f->registered = true;
    ++f->owner->count;
    return DuckDBSuccess;
}

typedef struct {
    copy_function *fn;
    const ib_copy *spec;
    owned bind, global;
    idx_t count;
    duckdb_logical_type types[];
} writer;

#define STAGE(stage) \
    static void set_##stage(duckdb_copy_function h, duckdb_copy_function_##stage##_t callback) { \
        copy_function *f = builder(h); \
        if (f && callback) f->stage = callback; \
    } \
    static void stage##_set_error(duckdb_copy_function_##stage##_info info, const char *error) { \
        if (info && error) ib_duck_error(error); \
    } \
    static void *stage##_get_extra_info(duckdb_copy_function_##stage##_info info) { \
        return info ? ((writer *)info->internal_ptr)->fn->extra.data : NULL; \
    } \
    static duckdb_client_context stage##_get_client_context(duckdb_copy_function_##stage##_info info) { \
        return info ? ib_duck_client_context(NULL, ((writer *)info->internal_ptr)->fn->config) : NULL; \
    }
#define GET(stage, field, member) \
    static void *stage##_get_##field(duckdb_copy_function_##stage##_info info) { \
        return info ? ((writer *)info->internal_ptr)->member.data : NULL; \
    }
STAGE(bind)
STAGE(global_init)
STAGE(sink)
STAGE(finalize)
GET(global_init, bind_data, bind)
GET(sink, bind_data, bind)
GET(sink, global_state, global)
GET(finalize, bind_data, bind)
GET(finalize, global_state, global)
#undef GET
#undef STAGE

static void bind_set_bind_data(duckdb_copy_function_bind_info info, void *data, duckdb_delete_callback_t destroy) {
    if (info) replace(&((writer *)info->internal_ptr)->bind, data, destroy);
}

static void global_init_set_global_state(duckdb_copy_function_global_init_info info, void *data,
                                         duckdb_delete_callback_t destroy) {
    if (info) replace(&((writer *)info->internal_ptr)->global, data, destroy);
}

static const char *global_init_get_file_path(duckdb_copy_function_global_init_info info) {
    return info ? ((writer *)info->internal_ptr)->spec->path : NULL;
}

static idx_t bind_get_column_count(duckdb_copy_function_bind_info info) {
    return info ? ((writer *)info->internal_ptr)->count : 0;
}

static duckdb_logical_type bind_get_column_type(duckdb_copy_function_bind_info info, idx_t i) {
    return i < bind_get_column_count(info) ? ib_duck_clone_type(((writer *)info->internal_ptr)->types[i]) : NULL;
}

/* COPY TO receives a STRUCT with upper-case option names, or a null
   duckdb_value when no options were supplied. Values are owned by the caller. */
static duckdb_value bind_get_options(duckdb_copy_function_bind_info info) {
    if (!info) return NULL;
    const ib_copy *spec = ((writer *)info->internal_ptr)->spec;
    duckdb_ext_api_v1 api;
    ib_duck_types_api(&api);
    if (!spec->option_count) return api.duckdb_create_null_value();
    idx_t n = spec->option_count;
    duckdb_logical_type *types = calloc(n, sizeof(*types));
    duckdb_value *values = calloc(n, sizeof(*values));
    const char **names = calloc(n, sizeof(*names));
    duckdb_value result = NULL;
    if (!types || !values || !names) goto done;
    for (idx_t i = 0; i < n; ++i) {
        char *name = strdup(spec->options[i].name);
        if (!name) goto done;
        names[i] = name;
        for (; *name; ++name) if (*name >= 'a' && *name <= 'z') *name -= 'a' - 'A';
        types[i] = ib_duck_logical(NULL, spec->options[i].type);
        if (!types[i]) goto done;
        values[i] = ib_duck_value(NULL, spec->values + i, ib_duck_type_id(types[i]));
        if (!values[i]) goto done;
    }
    duckdb_logical_type record = api.duckdb_create_struct_type(types, names, n);
    if (record) result = api.duckdb_create_struct_value(record, values);
    ib_duck_destroy_type(&record);
done:
    for (idx_t i = 0; i < n; ++i) {
        if (names) free((void *)names[i]);
        if (types) ib_duck_destroy_type(types + i);
        if (values) api.duckdb_destroy_value(values + i);
    }
    free(types);
    free(values);
    free(names);
    if (!result) ib_duck_error("could not convert DuckDB COPY options");
    return result;
}

static void release_writer(writer *w) {
    replace(&w->global, NULL, NULL);
    replace(&w->bind, NULL, NULL);
    for (idx_t i = 0; i < w->count; ++i) ib_duck_destroy_type(w->types + i);
    free(w);
}

/* A single state pointer distinguishes read and write at dispatch. The
   table cursor owns its input schema after initialization. */
typedef struct {
    bool from;
    struct scan *scan;
    writer *out;
} transfer;

static int32_t start(ib_call *call) {
    copy_function *f = call->user;
    const ib_copy *spec = call->other;
    ib_duck_scope previous = ib_duck_enter(call->error, ((copy_function *)call->user)->config);
    if (!spec || !spec->path || !spec->schema.count || spec->schema.count > 1024 ||
        (spec->from ? !f->reader : !f->sink)) {
        ib_duck_error(spec && spec->from ? "unsupported DuckDB COPY FROM" : "unsupported DuckDB COPY TO");
        return ib_duck_leave(previous);
    }
    transfer *t = calloc(1, sizeof(*t));
    if (!t) {
        ib_duck_error("out of memory starting DuckDB COPY");
        return ib_duck_leave(previous);
    }
    t->from = spec->from;
    if (t->from) {
        ib_call open = *call;
        open.state = &t->scan;
        if (!ib_duck_copy_from(&open, f->reader)) ib_duck_error("could not open DuckDB COPY FROM");
    } else {
        writer *w = calloc(1, sizeof(*w) + spec->schema.count * sizeof(*w->types));
        t->out = w;
        if (!w) ib_duck_error("out of memory starting DuckDB COPY TO");
        else {
            w->fn = f;
            w->spec = spec;
            w->count = spec->schema.count;
            for (idx_t i = 0; i < w->count; ++i) {
                w->types[i] = ib_duck_query_type(&spec->schema, spec->schema.columns[i].type);
                if (!w->types[i]) ib_duck_error("unsupported DuckDB COPY TO column type");
            }
            struct _duckdb_copy_function_bind_info bind = {w};
            struct _duckdb_copy_function_global_init_info init = {w};
            if (!ib_duck_failed() && f->bind) f->bind(&bind);
            if (!ib_duck_failed() && f->global_init) f->global_init(&init);
            w->spec = NULL;
            if (ib_duck_failed()) release_writer(w);
        }
    }
    if (ib_duck_failed()) free(t);
    else *(transfer **)call->state = t;
    return ib_duck_leave(previous);
}

static int32_t send(ib_call *call) {
    transfer *t = *(transfer **)call->state;
    if (t->from) {
        copy_function *f = call->user;
        ib_call read = *call;
        read.state = &t->scan;
        int32_t ok = f->reader->desc.update(&read);
        call->count = read.count;
        call->release = read.release;
        call->owner = read.owner;
        return ok;
    }
    ib_duck_scope previous = ib_duck_enter(call->error, ((copy_function *)call->user)->config);
    writer *w = t->out;
    if (call->argc != w->count) ib_duck_error("DuckDB COPY TO column count changed");
    ib_query_result rows = {.count = call->count, .schema.count = w->count, .columns = call->args};
    struct _duckdb_copy_function_sink_info info = {w};
    for (idx_t at = 0; at < call->count && !ib_duck_failed();) {
        idx_t n = call->count - at;
        if (n > IB_DUCK_VECTOR_SIZE) n = IB_DUCK_VECTOR_SIZE;
        duckdb_data_chunk chunk = ib_duck_query_chunk(&rows, w->types, at, n);
        if (!chunk) ib_duck_error("could not convert DuckDB COPY TO batch");
        else if (!ib_duck_failed()) w->fn->sink(&info, chunk);
        ib_duck_free_chunk(chunk);
        at += n;
    }
    return ib_duck_leave(previous);
}

static int32_t finish(ib_call *call) {
    ib_duck_scope previous = ib_duck_enter(call->error, ((copy_function *)call->user)->config);
    writer *w = (*(transfer **)call->state)->out;
    if (w && w->fn->finalize) {
        struct _duckdb_copy_function_finalize_info info = {w};
        w->fn->finalize(&info);
    }
    return ib_duck_leave(previous);
}

static int32_t destroy(ib_call *call) {
    transfer *t = *(transfer **)call->state;
    if (t->from) {
        copy_function *f = call->user;
        ib_call close = *call;
        close.state = &t->scan;
        int32_t ok = f->reader->desc.destroy(&close);
        free(t);
        return ok;
    }
    ib_duck_scope previous = ib_duck_enter(call->error, ((copy_function *)call->user)->config);
    release_writer(t->out);
    free(t);
    return ib_duck_leave(previous);
}

void ib_duck_copy_functions(ib_duck_copies *copies, ib_function *out) {
    for (copy_function *f = copies->first; f; f = f->next) {
        if (f->registered)
            *out++ = (ib_function){.name = f->name, .kind = IB_COPY, .user = f,
                                   .state_size = sizeof(transfer *), .init = start, .update = send,
                                   .finalize = finish, .destroy = destroy};
    }
}

void ib_duck_copy_api(duckdb_ext_api_v1 *api) {
    api->duckdb_create_copy_function = create_copy_function;
    api->duckdb_register_copy_function = register_copy_function;
    api->duckdb_destroy_copy_function = destroy_copy_function;
#define INSTALL(name) api->duckdb_copy_function_##name = name
#define INSTALL_STAGE(stage) \
    INSTALL(set_##stage); \
    INSTALL(stage##_set_error); \
    INSTALL(stage##_get_client_context); \
    INSTALL(stage##_get_extra_info)
    INSTALL(set_name);
    INSTALL(set_extra_info);
    INSTALL(set_copy_from_function);
    INSTALL_STAGE(bind);
    INSTALL_STAGE(global_init);
    INSTALL_STAGE(sink);
    INSTALL_STAGE(finalize);
    INSTALL(bind_get_column_count);
    INSTALL(bind_get_column_type);
    INSTALL(bind_get_options);
    INSTALL(bind_set_bind_data);
    INSTALL(global_init_get_bind_data);
    INSTALL(global_init_set_global_state);
    INSTALL(global_init_get_file_path);
    INSTALL(sink_get_bind_data);
    INSTALL(sink_get_global_state);
    INSTALL(finalize_get_bind_data);
    INSTALL(finalize_get_global_state);
#undef INSTALL_STAGE
#undef INSTALL
}
