#define _POSIX_C_SOURCE 200809L
#include "bridge.h"
#include "copy.h"
#include "files.h"
#include "replacements.h"
#include "runtime.h"

#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "unsupported.inc"

/* A v1 setter or callback often has no error return. Remember failures even
   when an extension ignores an API result or overwrites its own error. */
static _Thread_local ib_duck_scope active;

ib_duck_scope ib_duck_enter(char *error, const ib_duck_config *config) {
    ib_duck_scope previous = active;
    active.error = error;
    /* Nested query result conversions have their own error buffer but
       keep the connection authority of the enclosing callback. */
    if (config) active.owner = config->owner;
    if (error) *error = 0;
    return previous;
}

/* A detached bind-data destructor or library finalizer can release an
   existing connection without acquiring the right to run host queries. */
ib_duck_scope ib_duck_cleanup(const ib_duck_config *config) {
    ib_duck_scope previous = active;
    active = (ib_duck_scope){.releasing = config->owner};
    return previous;
}

bool ib_duck_failed(void) {
    return active.error && active.error[0];
}

int32_t ib_duck_leave(ib_duck_scope previous) {
    bool success = !ib_duck_failed();
    active = previous;
    return success;
}

void ib_duck_error(const char *message) {
    if (active.error && !*active.error)
        snprintf(active.error, IB_ERROR_SIZE, "%s", message && *message ? message : "DuckDB extension error");
}

static duckdb_state fail(const char *message) {
    ib_duck_error(message);
    return DuckDBError;
}

static void *allocate(size_t bytes) {
    void *p = calloc(1, bytes);
    if (!p) ib_duck_error("out of memory in DuckDB adapter");
    return p;
}

static char *copy_text(const char *text) {
    size_t bytes = strlen(text) + 1;
    char *copy = allocate(bytes);
    if (copy) memcpy(copy, text, bytes);
    return copy;
}

static const char *library_version(void) { return "v2.0.1"; }

typedef struct {
    void *data;
    duckdb_delete_callback_t destroy;
} scalar_data;

static void assign_data(scalar_data *slot, void *data, duckdb_delete_callback_t destroy) {
    if (slot->data && slot->data != data && slot->destroy) slot->destroy(slot->data);
    *slot = (scalar_data){data, destroy};
}

/* A native invocation can span several DuckDB chunks. Never put a binding
   or local state on the registration, even for serialized functions: an
   extension can issue a nested query from one of its callbacks. */
typedef struct {
    ib_duck_function *fn;
    ib_call *call;
    scalar_data bind, local;
    duckdb_copy_callback_t copy;
} scalar_call;

static int32_t scalar(ib_call *call) {
    ib_duck_function *fn = call->user;
    scalar_call state = {.fn = fn, .call = call};
    struct _duckdb_function_info info = {&state};
    ib_duck_scope previous = ib_duck_enter(call->error, fn->config);
    if (fn->scalar_bind) {
        struct _duckdb_bind_info bind = {&state};
        fn->scalar_bind(&bind);
        /* Give the executor its own binding when the extension supplies a
           copier. Otherwise move the original into execution. */
        if (!ib_duck_failed() && state.copy && state.bind.data) {
            void *copy = state.copy(state.bind.data);
            if (!copy) ib_duck_error("could not copy DuckDB scalar bind data");
            else {
                if (state.bind.destroy) state.bind.destroy(state.bind.data);
                state.bind.data = copy;
            }
        }
    }
    if (!ib_duck_failed() && fn->scalar_init) {
        struct _duckdb_init_info init = {&state};
        fn->scalar_init(&init);
    }
    for (idx_t offset = 0; offset < call->count && !ib_duck_failed();) {
        idx_t count = call->count - offset;
        if (count > IB_DUCK_VECTOR_SIZE) count = IB_DUCK_VECTOR_SIZE;
        bool strict = !(fn->desc.flags & IB_CALLED_ON_NULL);
        if (strict) {
            bool any = false;
            for (idx_t i = 0; i < count && !any; ++i) {
                any = true;
                for (idx_t arg = 0; arg < call->argc; ++arg)
                    if (!call->args[arg].valid[offset + i]) { any = false; break; }
            }
            if (!any) {
                memset(call->out->valid + offset, 0, count);
                offset += count;
                continue;
            }
        }
        duckdb_data_chunk input = NULL;
        duckdb_vector output = NULL;
        if (!ib_duck_input_slice(call, offset, count, &input) || !ib_duck_output(call, count, &output)) {
            ib_duck_error("could not create DuckDB scalar vectors");
        } else if (!ib_duck_failed()) {
            fn->scalar(&info, input, output);
            if (!ib_duck_failed() && !ib_duck_store_slice(call, offset, count, output))
                ib_duck_error("could not store DuckDB scalar result");
            if (strict && !ib_duck_failed()) {
                for (idx_t arg = 0; arg < call->argc; ++arg)
                    for (idx_t i = offset; i < offset + count; ++i)
                        if (!call->args[arg].valid[i]) call->out->valid[i] = 0;
            }
        }
        ib_duck_free_vector(output);
        ib_duck_free_chunk(input);
        offset += count;
    }
    assign_data(&state.local, NULL, NULL);
    assign_data(&state.bind, NULL, NULL);
    return ib_duck_leave(previous);
}

/* DuckDB copies signatures into sets and into the catalog. Copies share
   ownership of extra_info, which may point into the loadable library. */
typedef struct {
    size_t refs;
    void *data;
    duckdb_delete_callback_t destroy;
} extra_info;

typedef struct definition {
    ib_duck_function fn;
    uint64_t tags[IB_MAX_DYNAMIC_ARGS];
    ib_dynamic_table table;
    const char *names[IB_MAX_DYNAMIC_ARGS];
    duckdb_logical_type varargs;
    int64_t cost;
    extra_info *extra;
    struct definition *next;
} definition;

typedef struct {
    char *name;
    definition *members, **tail;
} function_set;

/* Track entrypoint handles so an early return cannot strand a builder,
   set or connection. Their opaque DuckDB handles are the first members. */
typedef struct handle {
    union {
        struct _duckdb_scalar_function scalar;
        struct _duckdb_cast_function cast;
        struct _duckdb_aggregate_function aggregate;
        struct _duckdb_scalar_function_set scalar_set;
        struct _duckdb_aggregate_function_set aggregate_set;
        struct _duckdb_connection connection;
        struct _duckdb_table_function table;
    } as;
    idx_t connection_id;
    definition *builder;
    function_set set;
    struct handle *next, **prev;
} handle;

typedef struct {
    uint16_t first, end;
} slot_range;

typedef struct {
    const char *version, *minimum;
    const slot_range *ranges;
} unstable_layout;

typedef struct module {
    ib_extension_with_types desc;
    ib_registry registry;
    ib_host host;
    char name[256], version[33];
    const unstable_layout *unstable;
    void *legacy_api;
    void *library;
    void *adapter;
    const ib_extension *dependency;
    bool alias_loaded, skipped;
    duckdb_ext_api_v1 api;
    struct _duckdb_extension_info info;
    duckdb_database db;
    handle *handles;
    ib_duck_files files;
    idx_t last_connection;
    ib_duck_replacements replacements;
    ib_duck_copies copies;
    ib_duck_config config;
    definition *registered, **tail;
    definition *skipped_tables;
    size_t alias_count;
    duckdb_logical_type aliases[1024];
    ib_function *functions;
    bool requested, executed_sql;
    /* Never expose a module pointer as a private DatabaseWrapper. */
    struct _duckdb_database database;
} module;

static _Thread_local module *loading;

/* A connection is opaque just like the database. Match a live handle by
   identity before reading anything beyond the public word. Builders share
   this list during registration and never have a connection ID. */
static handle *connection_handle(module *m, duckdb_connection con) {
    if (!m || !con) return NULL;
    for (handle *h = m->handles; h; h = h->next)
        if (h->connection_id && con == &h->as.connection) return h;
    return NULL;
}

ib_duck_replacements *ib_duck_loading_replacements(duckdb_database db) {
    return loading && db == &loading->database ? &loading->replacements : NULL;
}

ib_duck_copies *ib_duck_loading_copies(duckdb_connection con) {
    return loading && (!con || connection_handle(loading, con)) ? &loading->copies : NULL;
}

static void release_extra(extra_info *extra) {
    if (extra && !--extra->refs) {
        if (extra->destroy) extra->destroy(extra->data);
        free(extra);
    }
}

static void free_definitions(definition *d) {
    while (d) {
        definition *next = d->next;
        release_extra(d->extra);
        free((void *)d->fn.desc.name);
        ib_duck_destroy_type(&d->varargs);
        ib_duck_destroy_type(&d->fn.result);
        for (idx_t i = 0; i < IB_MAX_DYNAMIC_ARGS; ++i) {
            ib_duck_destroy_type(&d->fn.args[i]);
            free((void *)d->names[i]);
        }
        free(d);
        d = next;
    }
}

static handle *module_handle(module *m) {
    if (!m) {
        ib_duck_error("DuckDB registration is only available during initialization");
        return NULL;
    }
    handle *h = allocate(sizeof(*h));
    if (h) {
        h->prev = &m->handles;
        h->next = m->handles;
        if (h->next) h->next->prev = &h->next;
        m->handles = h;
    }
    return h;
}

static handle *create_handle(void) { return module_handle(loading); }

static void destroy_handle(handle *h) {
    if (!h) return;
    *h->prev = h->next;
    if (h->next) h->next->prev = h->prev;
    free_definitions(h->builder);
    free_definitions(h->set.members);
    free(h->set.name);
    free(h);
}

static duckdb_state connect_db(duckdb_database db, duckdb_connection *out) {
    if (out) *out = NULL;
    /* A package may supply a private copy of the borrowed handle. Only
       the exact opaque handle issued to this module is usable. Never read
       through the caller's pointer, including after initialization. */
    module *m = active.owner;
    if (!m || !out || !db) return fail("invalid DuckDB database");
    if (db != &m->database)
        return fail("invalid DuckDB database: this extension must pass its original opaque get_database handle");
    handle *h = module_handle(m);
    if (!h) return DuckDBError;
    h->connection_id = ++m->last_connection;
    *out = &h->as.connection;
    return DuckDBSuccess;
}

const ib_host *ib_duck_host(duckdb_connection con) {
    return connection_handle(active.owner, con) ? &active.owner->host : NULL;
}

void ib_duck_executed(const ib_host *host) {
    if (loading && host == &loading->host) loading->executed_sql = true;
}

static const char *skip_space(const char *s) {
    return s + strspn(s, " \t\r\n\f\v");
}

static bool take_word(const char **sql, const char *word) {
    size_t n = strlen(word);
    if (strncasecmp(*sql, word, n)) return false;
    const char *end = *sql + n, *next = skip_space(end);
    if (end == next && *end && *end != ';') return false;
    *sql = next;
    return true;
}

/* Alias entry points issue result-less INSTALL and LOAD statements.
   An explicitly supplied local package is already installed. Only LOAD
   of that exact name publishes its descriptors. Never resolve a path
   or a repository from the extension's SQL. */
bool ib_duck_alias_command(duckdb_connection con, const char *sql) {
    if (!loading || !loading->dependency || !connection_handle(loading, con) || !sql) return false;
    sql = skip_space(sql);
    bool install = take_word(&sql, "install");
    if (!install && !take_word(&sql, "load")) return false;
    if (!take_word(&sql, loading->dependency->name)) return false;
    if (install && take_word(&sql, "from") && !take_word(&sql, "community")) return false;
    if (*sql == ';') sql = skip_space(sql + 1);
    if (*sql) return false;
    if (!install) loading->alias_loaded = true;
    return true;
}

static void disconnect(duckdb_connection *con) {
    if (!con || !*con) return;
    handle *h = connection_handle(active.owner ? active.owner : active.releasing, *con);
    if (!h) {
        ib_duck_error("invalid DuckDB connection during disconnect");
        return;
    }
    destroy_handle(h);
    *con = NULL;
}

/* The invoking Iceblood session has ID zero. Adapter connections created
   by the extension have distinct IDs. A retained context owns its ID and
   does not borrow a connection handle that might be disconnected. */
typedef struct {
    struct _duckdb_client_context handle;
    idx_t id;
    ib_duck_config *config;
    ib_duck_files *files;
    ib_duck_resource resource;
} client_context;

ib_duck_config *ib_duck_loading_config(duckdb_connection con) {
    return loading && (!con || connection_handle(loading, con)) ? &loading->config : NULL;
}

ib_duck_config *ib_duck_context_config(duckdb_client_context ctx) {
    return ctx ? ((client_context *)ctx)->config : NULL;
}

static duckdb_client_context new_context(duckdb_connection con, ib_duck_config *config, ib_duck_files *files) {
    handle *h = connection_handle(active.owner, con);
    if (con && !h) {
        ib_duck_error("invalid DuckDB connection for client context");
        return NULL;
    }
    client_context *ctx = allocate(sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->config = config;
    if (h) {
        ctx->id = h->connection_id;
        ctx->config = &active.owner->config;
    }
    if (!files && ctx->config && ctx->config->owner) files = &ctx->config->owner->files;
    ctx->files = files;
    ib_duck_track(files, &ctx->resource, ctx, -1);
    return &ctx->handle;
}

duckdb_client_context ib_duck_client_context(duckdb_connection con, ib_duck_config *config) {
    return new_context(con, config, NULL);
}

duckdb_client_context ib_duck_table_context(ib_duck_config *config, ib_duck_files *files) {
    /* read_stat at f8ff95c keeps its handle only in bind data, then
       releases the payload with duckdb_free, abandoning both the context
       and the descriptor. Limit that cleanup to the audited release.
       Other readers may retain all three objects in extra_info. */
    module *m = config ? config->owner : NULL;
    if (!m || strcmp(m->name, "read_stat") || strcmp(m->version, "f8ff95c")) files = NULL;
    return new_context(NULL, config, files);
}

ib_duck_files *ib_duck_context_files(duckdb_client_context ctx) {
    return ((client_context *)ctx)->files;
}

static void connection_get_client_context(duckdb_connection con, duckdb_client_context *out) {
    if (out) *out = con ? ib_duck_client_context(con, NULL) : NULL;
}

static void bind_context(duckdb_bind_info info, duckdb_client_context *out) {
    if (info && out) *out = ib_duck_client_context(NULL, ((scalar_call *)info->internal_ptr)->fn->config);
}

static void scalar_function_init_get_client_context(duckdb_init_info info, duckdb_client_context *out) {
    if (info && out) *out = ib_duck_client_context(NULL, ((scalar_call *)info->internal_ptr)->fn->config);
}

static idx_t client_context_get_connection_id(duckdb_client_context ctx) {
    return ctx ? ((client_context *)ctx)->id : 0;
}

static void destroy_client_context(duckdb_client_context *ctx) {
    if (ctx && *ctx) {
        ib_duck_release(&((client_context *)*ctx)->resource);
        *ctx = NULL;
    }
}

static handle *create_builder(uint64_t kind) {
    handle *h = create_handle();
    if (!h) return NULL;
    h->builder = allocate(sizeof(definition));
    if (!h->builder) {
        destroy_handle(h);
        return NULL;
    }
    h->builder->fn.desc.kind = kind;
    h->builder->fn.config = &loading->config;
    h->builder->fn.registry = &loading->registry;
    return h;
}

static handle *create_set(const char *name) {
    if (!name || !*name) {
        ib_duck_error("missing DuckDB function set name");
        return NULL;
    }
    handle *h = create_handle();
    if (!h) return NULL;
    h->set.name = copy_text(name);
    if (!h->set.name) {
        destroy_handle(h);
        return NULL;
    }
    h->set.tail = &h->set.members;
    return h;
}

static definition *snapshot(definition *src, const char *name) {
    definition *copy = allocate(sizeof(*copy));
    if (!copy) return NULL;
    *copy = *src;
    copy->next = NULL;
    copy->fn.desc.name = copy_text(name);
    if (!copy->fn.desc.name) {
        free(copy);
        return NULL;
    }
    if (copy->extra) ++copy->extra->refs;
    ib_duck_retain_type(copy->varargs);
    ib_duck_retain_type(copy->fn.result);
    for (idx_t i = 0; i < IB_MAX_DYNAMIC_ARGS; ++i) ib_duck_retain_type(copy->fn.args[i]);
    copy->fn.desc.user = &copy->fn;
    copy->fn.desc.args = copy->tags;
    if (copy->fn.desc.kind == IB_TABLE) {
        memset(copy->names, 0, sizeof(copy->names));
        for (idx_t i = 0; i < IB_MAX_DYNAMIC_ARGS; ++i) {
            if (!src->names[i]) continue;
            copy->names[i] = copy_text(src->names[i]);
            if (!copy->names[i]) {
                free_definitions(copy);
                return NULL;
            }
        }
        copy->table.names = copy->table.positional == copy->fn.desc.argc ? NULL : copy->names;
        for (idx_t i = copy->table.positional; i < copy->fn.desc.argc && i < IB_MAX_DYNAMIC_ARGS; ++i)
            copy->table.optional |= UINT64_C(1) << i;
        copy->table.user = &copy->fn;
        copy->fn.desc.user = &copy->table;
    }
    return copy;
}

ib_duck_function *ib_duck_copy_table(duckdb_table_function table) {
    definition *src = table ? ((handle *)table)->builder : NULL;
    if (!src || src->fn.desc.kind != IB_TABLE || !src->fn.table_bind || !src->fn.table_init ||
        !src->fn.table_scan || src->fn.desc.argc > IB_MAX_DYNAMIC_ARGS) return NULL;
    definition *copy = snapshot(src, src->fn.desc.name ? src->fn.desc.name : "");
    if (!copy) return NULL;
    ib_duck_table_prepare(&copy->fn);
    return &copy->fn;
}

void ib_duck_release_table(ib_duck_function *fn) {
    free_definitions((definition *)fn);
}

static void set_name(definition *d, const char *name) {
    if (!name || !*name) {
        ib_duck_error("empty DuckDB function name");
        return;
    }
    char *copy = copy_text(name);
    free((void *)d->fn.desc.name);
    d->fn.desc.name = copy;
}

static void set_extra(definition *d, void *data, duckdb_delete_callback_t destroy) {
    if (!data) return;
    extra_info *extra = allocate(sizeof(*extra));
    if (!extra) {
        if (destroy) destroy(data);
        return;
    }
    *extra = (extra_info){1, data, destroy};
    release_extra(d->extra);
    d->extra = extra;
    d->fn.extra = data;
}

/* Keep the registered logical type independent of mutable builder
   handles. Casts and function signatures carry the same alias name. */
static duckdb_state register_logical_type(duckdb_connection con, duckdb_logical_type type,
                                          duckdb_create_type_info info) {
    if (!connection_handle(loading, con) || info || !type ||
        !ib_duck_exact_tag(&loading->registry, type) || loading->alias_count == 1024)
        return fail("invalid DuckDB custom type registration");
    const char *alias = ib_duck_type_name(type);
    if (!alias || !*alias || strlen(alias) >= 4096 || !ib_duck_utf8(alias, strlen(alias)))
        return fail("invalid DuckDB custom type name");
    for (size_t i = 0; i < loading->alias_count; ++i)
        if (!strcasecmp(alias, ib_duck_type_name(loading->aliases[i])))
            return fail("duplicate DuckDB custom type");
    duckdb_logical_type copy = ib_duck_clone_type(type);
    if (!copy) return DuckDBError;
    loading->aliases[loading->alias_count++] = copy;
    return DuckDBSuccess;
}

/* DuckDB accepts positional and named setters in either order. The host
   expects the positional prefix followed by the optional named arguments. */
static void add_parameter(definition *d, duckdb_logical_type type, const char *name) {
    duckdb_type id = ib_duck_type_id(type);
    if (id == DUCKDB_TYPE_INVALID) {
        ib_duck_error("invalid DuckDB argument type");
        return;
    }
    idx_t i = d->fn.desc.argc++;
    if (i >= IB_MAX_DYNAMIC_ARGS) return;
    if (name) {
        for (idx_t j = d->table.positional; j < i; ++j) {
            if (d->names[j] && !strcasecmp(d->names[j], name)) {
                ib_duck_error("duplicate DuckDB named parameter");
                return;
            }
        }
        d->names[i] = copy_text(name);
    } else if (d->fn.desc.kind == IB_TABLE) {
        for (; i > d->table.positional; --i) {
            d->names[i] = d->names[i - 1];
            d->tags[i] = d->tags[i - 1];
            d->fn.args[i] = d->fn.args[i - 1];
        }
        d->names[i] = NULL;
        ++d->table.positional;
    }
    d->fn.args[i] = ib_duck_clone_type(type);
    if (id == DUCKDB_TYPE_ANY) d->tags[i] = IB_ANY;
    else if (id == DUCKDB_TYPE_LIST && ib_duck_type_id(ib_duck_member(type, 0)) == DUCKDB_TYPE_ANY)
        d->tags[i] = IB_ANY_LIST;
    else if (id == DUCKDB_TYPE_MAP && ib_duck_type_id(ib_duck_member(type, 0)) == DUCKDB_TYPE_ANY &&
             ib_duck_type_id(ib_duck_member(type, 1)) == DUCKDB_TYPE_ANY)
        d->tags[i] = IB_ANY_MAP;
    else if (d->fn.desc.kind == IB_TABLE) d->tags[i] = ib_duck_exact_tag(d->fn.registry, type);
    else d->tags[i] = ib_duck_tag(d->fn.registry, type);
}

static duckdb_state add_to_set(handle *set, handle *fn) {
    if (!set || !fn || !fn->builder) return fail("invalid DuckDB function set member");
    definition *d = snapshot(fn->builder, set->set.name);
    if (!d) return DuckDBError;
    *set->set.tail = d;
    set->set.tail = &d->next;
    return DuckDBSuccess;
}

static duckdb_state skip(const char *name, const char *reason, unsigned detail) {
    loading->skipped = true;
    fprintf(stderr, "DuckDB partial: %s: %s: unsupported %s (%u)\n", loading->name, name, reason, detail);
    return DuckDBSuccess;
}

static duckdb_state register_one(definition *d) {
    ib_duck_function *fn = &d->fn;
    const char *name = fn->desc.name;
    if (!name || !*name || ib_duck_type_id(fn->result) == DUCKDB_TYPE_INVALID)
        return fail("incomplete DuckDB function signature");
    if (fn->desc.kind == IB_SCALAR ? !fn->scalar : (!fn->size || !fn->init || !fn->update ||
                                                    !fn->combine || !fn->finalize))
        return fail("missing DuckDB function callback");
    if (fn->desc.argc + !!d->varargs > IB_MAX_ARGS)
        return skip(name, "argument count", (unsigned)fn->desc.argc);
    if (!fn->desc.result) return skip(name, "return type", ib_duck_type_id(fn->result));
    for (idx_t i = 0; i < fn->desc.argc; ++i) {
        if (!fn->args[i]) return fail("invalid DuckDB argument type");
        if (!d->tags[i]) return skip(name, "argument type", ib_duck_type_id(fn->args[i]));
    }
    if (loading->desc.base.count == 65535) return fail("too many DuckDB functions");
    definition *copy = snapshot(d, name);
    if (!copy) return DuckDBError;
    if (d->varargs) {
        add_parameter(copy, d->varargs, NULL);
        if (ib_duck_failed() || !copy->tags[fn->desc.argc]) {
            free_definitions(copy);
            return skip(name, "variadic type", ib_duck_type_id(d->varargs));
        }
        copy->fn.desc.flags |= IB_VARIADIC;
    }
    for (definition *other = loading->registered; other; other = other->next) {
        if (other->fn.desc.kind == IB_TABLE || strcasecmp(name, other->fn.desc.name)) continue;
        if (fn->desc.kind != other->fn.desc.kind) {
            free_definitions(copy);
            return fail("conflicting DuckDB function kinds");
        }
        if (copy->fn.desc.argc != other->fn.desc.argc && !copy->varargs && !other->varargs) continue;
        // Resolve overloaded numeric parameters on exact widths without
        // erasing JSON aliases or the physical layout for narrow vectors.
        for (idx_t i = 0; i < copy->fn.desc.argc; ++i)
            if (!ib_any_parameter(copy->tags[i])) copy->tags[i] = ib_duck_exact_tag(fn->registry, copy->fn.args[i]);
        for (idx_t i = 0; i < other->fn.desc.argc; ++i)
            if (!ib_any_parameter(other->tags[i])) other->tags[i] = ib_duck_exact_tag(fn->registry, other->fn.args[i]);
        if (copy->fn.desc.argc == other->fn.desc.argc && !!copy->varargs == !!other->varargs &&
            !memcmp(copy->tags, other->tags, copy->fn.desc.argc * sizeof(*copy->tags))) {
            free_definitions(copy);
            return fail("duplicate or indistinguishable DuckDB overload");
        }
    }
    if (fn->desc.kind == IB_SCALAR) {
        copy->fn.desc.scalar = scalar;
        if (fn->scalar_bind) copy->fn.desc.flags |= IB_CONSTANT_ARGUMENTS;
    } else if (!ib_duck_aggregate_prepare(&copy->fn) || ib_duck_failed()) {
        free_definitions(copy);
        return fail("could not prepare DuckDB aggregate");
    }
    *loading->tail = copy;
    loading->tail = &copy->next;
    ++loading->desc.base.count;
    return DuckDBSuccess;
}

static duckdb_state register_members(duckdb_connection con, definition *members) {
    if (!connection_handle(loading, con) || !members)
        return fail("invalid DuckDB registration");
    for (definition *d = members; d; d = d->next)
        if (ib_duck_failed() || register_one(d) != DuckDBSuccess) return DuckDBError;
    return DuckDBSuccess;
}

static void *get_extra(duckdb_function_info info) {
    ib_duck_function *fn = info ? info->internal_ptr : NULL;
    return fn ? fn->extra : NULL;
}

static void *scalar_function_get_extra_info(duckdb_function_info info) {
    return info ? ((scalar_call *)info->internal_ptr)->fn->extra : NULL;
}

static void *scalar_function_get_bind_data(duckdb_function_info info) {
    return info ? ((scalar_call *)info->internal_ptr)->bind.data : NULL;
}

static void *scalar_function_get_state(duckdb_function_info info) {
    return info ? ((scalar_call *)info->internal_ptr)->local.data : NULL;
}

static void *scalar_function_bind_get_extra_info(duckdb_bind_info info) {
    return info ? ((scalar_call *)info->internal_ptr)->fn->extra : NULL;
}

static void scalar_function_bind_set_error(duckdb_bind_info info, const char *message) {
    if (info && message) ib_duck_error(message);
}

static void scalar_function_set_bind_data(duckdb_bind_info info, void *data, duckdb_delete_callback_t destroy) {
    if (info) assign_data(&((scalar_call *)info->internal_ptr)->bind, data, destroy);
}

static void scalar_function_set_bind_data_copy(duckdb_bind_info info, duckdb_copy_callback_t copy) {
    if (info) ((scalar_call *)info->internal_ptr)->copy = copy;
}

static void *scalar_function_init_get_extra_info(duckdb_init_info info) {
    return info ? ((scalar_call *)info->internal_ptr)->fn->extra : NULL;
}

static void *scalar_function_init_get_bind_data(duckdb_init_info info) {
    return info ? ((scalar_call *)info->internal_ptr)->bind.data : NULL;
}

static void scalar_function_init_set_error(duckdb_init_info info, const char *message) {
    if (info && message) ib_duck_error(message);
}

static void scalar_function_init_set_state(duckdb_init_info info, void *data, duckdb_delete_callback_t destroy) {
    if (info) assign_data(&((scalar_call *)info->internal_ptr)->local, data, destroy);
}

static idx_t scalar_function_bind_get_argument_count(duckdb_bind_info info) {
    return info ? ((scalar_call *)info->internal_ptr)->call->argc : 0;
}

/* An expression outlives the input vectors if the extension retains it.
   For a reference, keep the type via a NULL placeholder and never inspect
   a row. A literal NULL is foldable, so track that separately. */
typedef struct {
    struct _duckdb_expression handle;
    duckdb_value value;
    bool constant;
} expression;

static duckdb_expression scalar_function_bind_get_argument(duckdb_bind_info info, idx_t index) {
    if (index >= scalar_function_bind_get_argument_count(info)) return NULL;
    scalar_call *state = info->internal_ptr;
    ib_call *call = state->call;
    expression *expr = allocate(sizeof(*expr));
    if (!expr) return NULL;
    expr->constant = call->count && call->other && (*(const uint64_t *)call->other & (UINT64_C(1) << index));
    expr->value = ib_duck_bound_value(call, index, expr->constant);
    if (!expr->value) {
        free(expr);
        ib_duck_error("could not bind DuckDB scalar argument");
        return NULL;
    }
    return &expr->handle;
}

static void destroy_expression(duckdb_expression *expr) {
    if (expr && *expr) {
        ib_duck_destroy_value(&((expression *)*expr)->value);
        free(*expr);
        *expr = NULL;
    }
}

static duckdb_logical_type expression_return_type(duckdb_expression expr) {
    return expr ? ib_duck_clone_type(ib_duck_value_type(((expression *)expr)->value)) : NULL;
}

static bool expression_is_foldable(duckdb_expression expr) {
    return expr && ((expression *)expr)->constant;
}

static duckdb_error_data expression_fold(duckdb_client_context ctx, duckdb_expression expr, duckdb_value *out) {
    if (!expression_is_foldable(expr)) return NULL;
    if (!ctx || !out) return ib_duck_error_data(DUCKDB_ERROR_INVALID_INPUT, "invalid expression fold arguments");
    *out = ib_duck_clone_value(((expression *)expr)->value);
    return *out ? NULL : ib_duck_error_data(DUCKDB_ERROR_INVALID_INPUT, "could not copy folded value");
}

static void set_error(duckdb_function_info info, const char *message) {
    (void)info;
    ib_duck_error(message);
}

#define BUILDER(h) \
    if (!(h)) { ib_duck_error("missing DuckDB function builder"); return; } \
    definition *d = ((handle *)(h))->builder

#define BUILDERS(kind, id) \
    static duckdb_##kind##_function create_##kind##_function(void) { \
        handle *h = create_builder(id); \
        return h ? &h->as.kind : NULL; \
    } \
    static void destroy_##kind##_function(duckdb_##kind##_function *fn) { \
        if (fn) { destroy_handle((handle *)*fn); *fn = NULL; } \
    } \
    static void kind##_function_set_name(duckdb_##kind##_function fn, const char *name) { \
        BUILDER(fn); \
        set_name(d, name); \
    } \
    static void kind##_function_set_special_handling(duckdb_##kind##_function fn) { \
        BUILDER(fn); \
        d->fn.desc.flags |= IB_CALLED_ON_NULL; \
    } \
    static void kind##_function_add_parameter(duckdb_##kind##_function fn, duckdb_logical_type type) { \
        BUILDER(fn); \
        add_parameter(d, type, NULL); \
    } \
    static void kind##_function_set_return_type(duckdb_##kind##_function fn, duckdb_logical_type type) { \
        BUILDER(fn); \
        ib_duck_destroy_type(&d->fn.result); \
        d->fn.result = ib_duck_clone_type(type); \
        d->fn.desc.result = ib_duck_tag(d->fn.registry, type); \
    } \
    static void kind##_function_set_extra_info(duckdb_##kind##_function fn, void *data, duckdb_delete_callback_t cb) { \
        BUILDER(fn); \
        set_extra(d, data, cb); \
    } \
    static duckdb_state register_##kind##_function(duckdb_connection con, duckdb_##kind##_function fn) { \
        return register_members(con, fn ? ((handle *)fn)->builder : NULL); \
    } \
    static duckdb_##kind##_function_set create_##kind##_function_set(const char *name) { \
        handle *h = create_set(name); \
        return h ? &h->as.kind##_set : NULL; \
    } \
    static void destroy_##kind##_function_set(duckdb_##kind##_function_set *set) { \
        if (set) { destroy_handle((handle *)*set); *set = NULL; } \
    } \
    static duckdb_state add_##kind##_function_to_set(duckdb_##kind##_function_set set, duckdb_##kind##_function fn) { \
        return add_to_set((handle *)set, (handle *)fn); \
    } \
    static duckdb_state register_##kind##_function_set(duckdb_connection con, duckdb_##kind##_function_set set) { \
        return register_members(con, set ? ((handle *)set)->set.members : NULL); \
    }

BUILDERS(scalar, IB_SCALAR)
BUILDERS(aggregate, IB_AGGREGATE)

static duckdb_table_function create_table_function(void) {
    handle *h = create_builder(IB_TABLE);
    return h ? &h->as.table : NULL;
}

static void destroy_table_function(duckdb_table_function *fn) {
    if (fn) {
        destroy_handle((handle *)*fn);
        *fn = NULL;
    }
}

static void table_function_set_name(duckdb_table_function fn, const char *name) {
    BUILDER(fn);
    set_name(d, name);
}

static void table_function_set_extra_info(duckdb_table_function fn, void *data, duckdb_delete_callback_t cb) {
    BUILDER(fn);
    set_extra(d, data, cb);
}

static void table_function_add_parameter(duckdb_table_function fn, duckdb_logical_type type) {
    BUILDER(fn);
    add_parameter(d, type, NULL);
}

static void table_function_add_named_parameter(duckdb_table_function fn, const char *name, duckdb_logical_type type) {
    BUILDER(fn);
    size_t length = name ? strnlen(name, 4096) : 0;
    if (!length || length == 4096 || !ib_duck_utf8(name, length))
        ib_duck_error("invalid DuckDB table parameter name");
    else add_parameter(d, type, name);
}

static void table_function_set_bind(duckdb_table_function fn, duckdb_table_function_bind_t bind) {
    BUILDER(fn);
    d->fn.table_bind = bind;
}

static void table_function_set_init(duckdb_table_function fn, duckdb_table_function_init_t init) {
    BUILDER(fn);
    d->fn.table_init = init;
}

static void table_function_set_local_init(duckdb_table_function fn, duckdb_table_function_init_t init) {
    BUILDER(fn);
    d->fn.table_local_init = init;
}

static void table_function_set_function(duckdb_table_function fn, duckdb_table_function_t scan) {
    BUILDER(fn);
    d->fn.table_scan = scan;
}

/* Request all columns in schema order, even for a function which can
   implement projection pushdown. */
static void table_function_supports_projection_pushdown(duckdb_table_function fn, bool pushdown) {
    (void)pushdown;
    if (!fn) ib_duck_error("missing DuckDB table builder");
}

static duckdb_state register_table_function(duckdb_connection con, duckdb_table_function fn) {
    handle *h = (handle *)fn;
    if (!connection_handle(loading, con) || !h || !h->builder || ib_duck_failed())
        return fail("invalid DuckDB table registration");
    ib_duck_function *f = &h->builder->fn;
    const char *name = f->desc.name;
    if (!name || !*name || !f->table_bind || !f->table_init || !f->table_scan)
        return fail("incomplete DuckDB table function");
    for (definition *d = loading->skipped_tables; d; d = d->next)
        if (!strcasecmp(d->fn.desc.name, name)) return fail("duplicate DuckDB table function");
    for (definition *d = loading->registered; d; d = d->next)
        if (d->fn.desc.kind == IB_TABLE && !strcasecmp(d->fn.desc.name, name))
            return fail("duplicate DuckDB table function");
    if (loading->desc.base.count == 65535) return fail("too many DuckDB functions");
    definition *copy = snapshot(h->builder, name);
    if (!copy) return DuckDBError;
    const char *reason = NULL;
    unsigned detail = 0;
    if (f->desc.argc > IB_MAX_DYNAMIC_ARGS) {
        reason = "argument count";
        detail = (unsigned)f->desc.argc;
    } else {
        for (idx_t i = 0; i < f->desc.argc; ++i) {
            if (copy->tags[i]) continue;
            reason = "table argument type";
            detail = ib_duck_type_id(f->args[i]);
            break;
        }
    }
    if (reason) {
        copy->next = loading->skipped_tables;
        loading->skipped_tables = copy;
        return skip(name, reason, detail);
    }
    ib_duck_table_prepare(&copy->fn);
    *loading->tail = copy;
    loading->tail = &copy->next;
    ++loading->desc.base.count;
    return DuckDBSuccess;
}

static void scalar_function_set_bind(duckdb_scalar_function fn, duckdb_scalar_function_bind_t bind) {
    BUILDER(fn);
    if (bind) d->fn.scalar_bind = bind;
}

static void scalar_function_set_init(duckdb_scalar_function fn, duckdb_scalar_function_init_t init) {
    BUILDER(fn);
    if (init) d->fn.scalar_init = init;
}

static void scalar_function_set_varargs(duckdb_scalar_function fn, duckdb_logical_type type) {
    BUILDER(fn);
    ib_duck_destroy_type(&d->varargs);
    d->varargs = ib_duck_clone_type(type);
}

static void scalar_function_set_volatile(duckdb_scalar_function fn) {
    BUILDER(fn);
    d->fn.desc.flags |= IB_VOLATILE;
}

static void scalar_function_set_function(duckdb_scalar_function fn, duckdb_scalar_function_t function) {
    BUILDER(fn);
    d->fn.scalar = function;
}

static void aggregate_function_set_functions(duckdb_aggregate_function fn, duckdb_aggregate_state_size size,
                                             duckdb_aggregate_init_t init, duckdb_aggregate_update_t update,
                                             duckdb_aggregate_combine_t combine, duckdb_aggregate_finalize_t finalize) {
    BUILDER(fn);
    d->fn.size = size;
    d->fn.init = init;
    d->fn.update = update;
    d->fn.combine = combine;
    d->fn.finalize = finalize;
}

static void aggregate_function_set_destructor(duckdb_aggregate_function fn, duckdb_aggregate_destroy_t destroy) {
    BUILDER(fn);
    d->fn.destroy = destroy;
}

typedef struct {
    struct _duckdb_error_data handle;
    duckdb_error_type type;
    bool reported;
    char message[];
} error_data;

duckdb_error_data ib_duck_error_data(duckdb_error_type type, const char *message) {
    if (!message) message = "";
    error_data *err = allocate(sizeof(*err) + strlen(message) + 1);
    if (!err) return NULL;
    err->type = type;
    err->reported = true;
    strcpy(err->message, message);
    return &err->handle;
}

duckdb_error_data ib_duck_empty_error(void) {
    // A filesystem error accessor always returns an owned snapshot.
    return allocate(sizeof(error_data) + 1);
}

static void destroy_error_data(duckdb_error_data *err) {
    if (err) {
        free(*err);
        *err = NULL;
    }
}

static duckdb_error_type error_data_error_type(duckdb_error_data err) {
    return err ? ((error_data *)err)->type : DUCKDB_ERROR_INVALID_TYPE;
}

static const char *error_data_message(duckdb_error_data err) {
    return err ? ((error_data *)err)->message : NULL;
}

static bool error_data_has_error(duckdb_error_data err) {
    return err && ((error_data *)err)->reported;
}

static duckdb_error_data valid_utf8_check(const char *str, idx_t len) {
    if (ib_duck_utf8(str, len)) return NULL;
    return ib_duck_error_data(DUCKDB_ERROR_INVALID_INPUT, "invalid UTF-8");
}

#include "casts.h"

static void fill_api(duckdb_ext_api_v1 *api) {
    *api = defaults;
    api->duckdb_connect = connect_db;
    api->duckdb_malloc = malloc;
    api->duckdb_free = free;
#define INSTALL(name) api->duckdb_##name = name
    INSTALL(disconnect);
    INSTALL(library_version);
    api->duckdb_create_error_data = ib_duck_error_data;
    INSTALL(destroy_error_data);
    INSTALL(error_data_message);
    INSTALL(error_data_has_error);
    INSTALL(error_data_error_type);
    INSTALL(valid_utf8_check);
#define INSTALL_BUILDERS(kind) \
    INSTALL(create_##kind##_function); \
    INSTALL(destroy_##kind##_function); \
    INSTALL(kind##_function_set_name); \
    INSTALL(kind##_function_set_special_handling); \
    INSTALL(kind##_function_add_parameter); \
    INSTALL(kind##_function_set_return_type); \
    INSTALL(kind##_function_set_extra_info); \
    INSTALL(register_##kind##_function); \
    INSTALL(create_##kind##_function_set); \
    INSTALL(destroy_##kind##_function_set); \
    INSTALL(add_##kind##_function_to_set); \
    INSTALL(register_##kind##_function_set); \
    api->duckdb_##kind##_function_set_error = set_error
    INSTALL_BUILDERS(scalar);
    INSTALL_BUILDERS(aggregate);
    api->duckdb_aggregate_function_get_extra_info = get_extra;
    INSTALL(connection_get_client_context);
    INSTALL(client_context_get_connection_id);
    INSTALL(destroy_client_context);
    api->duckdb_scalar_function_get_client_context = bind_context;
    INSTALL(scalar_function_get_extra_info);
    INSTALL(scalar_function_get_bind_data);
    INSTALL(scalar_function_get_state);
    INSTALL(scalar_function_set_bind);
    INSTALL(scalar_function_bind_set_error);
    INSTALL(scalar_function_bind_get_extra_info);
    INSTALL(scalar_function_bind_get_argument_count);
    INSTALL(scalar_function_bind_get_argument);
    INSTALL(scalar_function_set_bind_data);
    INSTALL(scalar_function_set_bind_data_copy);
    INSTALL(scalar_function_set_init);
    INSTALL(scalar_function_init_get_client_context);
    INSTALL(scalar_function_init_get_extra_info);
    INSTALL(scalar_function_init_get_bind_data);
    INSTALL(scalar_function_init_set_error);
    INSTALL(scalar_function_init_set_state);
    INSTALL(destroy_expression);
    INSTALL(expression_return_type);
    INSTALL(expression_is_foldable);
    INSTALL(expression_fold);
    INSTALL(scalar_function_set_varargs);
    INSTALL(register_logical_type);
    INSTALL(create_cast_function);
    INSTALL(destroy_cast_function);
    INSTALL(cast_function_set_source_type);
    INSTALL(cast_function_set_target_type);
    INSTALL(cast_function_set_function);
    INSTALL(cast_function_set_implicit_cast_cost);
    INSTALL(cast_function_set_extra_info);
    INSTALL(cast_function_get_extra_info);
    INSTALL(cast_function_get_cast_mode);
    INSTALL(cast_function_set_error);
    INSTALL(cast_function_set_row_error);
    INSTALL(register_cast_function);
    INSTALL(scalar_function_set_volatile);
    INSTALL(scalar_function_set_function);
    INSTALL(aggregate_function_set_functions);
    INSTALL(aggregate_function_set_destructor);
    INSTALL(create_table_function);
    INSTALL(destroy_table_function);
    INSTALL(table_function_set_name);
    INSTALL(table_function_add_parameter);
    INSTALL(table_function_add_named_parameter);
    INSTALL(table_function_set_extra_info);
    INSTALL(table_function_set_bind);
    INSTALL(table_function_set_init);
    INSTALL(table_function_set_local_init);
    INSTALL(table_function_set_function);
    INSTALL(table_function_supports_projection_pushdown);
    INSTALL(register_table_function);
    ib_duck_types_api(api);
    ib_duck_config_api(api);
    ib_duck_files_api(api);
    ib_duck_vectors_api(api);
    ib_duck_table_api(api);
    ib_duck_query_api(api);
    ib_duck_arrow_api(api);
    ib_duck_replacements_api(api);
    ib_duck_copy_api(api);
}

static void close_module(void *user) {
    module *m = user;
    ib_duck_scope previous = ib_duck_cleanup(&m->config);
    /* An extra_info destructor can disconnect a retained connection or
       destroy another builder/set. Detach all remaining definitions first:
       every handle stays live until the extension releases it or its last
       destructor has returned, even when the entrypoint failed. */
    for (handle *h = m->handles; h; h = h->next) {
        if (h->builder) {
            *m->tail = h->builder;
            m->tail = &h->builder->next;
            h->builder = NULL;
        }
        if (h->set.members) {
            *m->tail = h->set.members;
            m->tail = h->set.tail;
            h->set.members = NULL;
            h->set.tail = &h->set.members;
        }
    }
    free_definitions(m->registered);
    free_definitions(m->skipped_tables);
    for (size_t i = 0; i < m->alias_count; ++i) ib_duck_destroy_type(&m->aliases[i]);
    ib_duck_replacements_close(&m->replacements);
    ib_duck_copies_close(&m->copies);
    /* A library finalizer can also disconnect a retained handle. */
    if (m->library) dlclose(m->library);
    while (m->handles) destroy_handle(m->handles);
    ib_duck_release_files(&m->files);
    ib_duck_leave(previous);
    if (m->dependency && m->dependency->close) m->dependency->close(m->dependency->user);
    if (m->adapter) dlclose(m->adapter);
    ib_duck_config_close(&m->config);
    free(m->functions);
    free(m->legacy_api);
    ib_registry_clear(&m->registry);
    free(m);
}

/* Only the stable C_STRUCT prefix is append-only. Validate both the package
   and the requested table before exposing any function pointers. */
static bool supported_stable(const char *version) {
    if (!version || strncmp(version, "v1.", 3) || version[3] < '2' || version[3] > '5' ||
        version[4] != '.' || !version[5]) return false;
    const char *patch = version + 5;
    if (*patch == '0' && patch[1]) return false;
    if (version[3] == '5' && (patch[1] || *patch > '6')) return false;
    return strspn(patch, "0123456789") == strlen(patch);
}

static void extension_error(duckdb_extension_info info, const char *message) {
    (void)info;
    ib_duck_error(message);
}

static duckdb_database *get_database(duckdb_extension_info info) {
    if (!loading || info != &loading->info) {
        ib_duck_error("invalid DuckDB extension handle");
        return NULL;
    }
    loading->db = &loading->database;
    return &loading->db;
}

static const void *get_api(duckdb_extension_info info, const char *version) {
    if (!loading || info != &loading->info) {
        ib_duck_error("invalid DuckDB extension handle");
        return NULL;
    }
    const unstable_layout *layout = loading->unstable;
    bool supported = layout ? version && (!strcmp(version, layout->version) ||
                                          (layout->minimum && !strcmp(version, layout->minimum)))
                            : supported_stable(version);
    if (!supported) {
        ib_duck_error("unsupported DuckDB C API version requested during initialization");
        return NULL;
    }
    loading->requested = true;
    return loading->legacy_api ? loading->legacy_api : &loading->api;
}

#if defined(__APPLE__)
#define OS "osx"
#elif defined(__linux__)
#define OS "linux"
#else
#error DuckDB adapter requires macOS or Linux
#endif

#if defined(__aarch64__) || defined(__arm64__)
#define ARCH "arm64"
#elif defined(__x86_64__)
#define ARCH "amd64"
#else
#error Unsupported DuckDB extension architecture
#endif

#if defined(__linux__) && !defined(__GLIBC__)
#define PLATFORM OS "_" ARCH "_musl"
#else
#define PLATFORM OS "_" ARCH
#endif

// DuckDB's scripts/append_metadata.cmake stores eight 32-byte fields in
// reverse order, followed by 256 signature bytes. Match the ABI, not trust:
// as for every native extension, the caller must trust the executable.
static bool matches(const char field[32], const char *expected) {
    size_t len = strlen(expected);
    return len <= 32 && !memcmp(field, expected, len) && !memcmp(field + len, (char[32]){0}, 32 - len);
}

/* The 1.5.x versions below share the first 546 slots of the pinned v2.0.1
   header. Earlier tables omit groups in the middle. Each range is [first,
   end) in that header, in the order of the older duckdb_extension.h. All
   shared structs match, including 1.3.0 VARINT (renamed BIGNUM, type 35). */
_Static_assert(offsetof(duckdb_ext_api_v1, duckdb_create_timestamp_tz_ns) == 546 * sizeof(void (*)(void)),
               "unexpected DuckDB C v1 prefix");

static const slot_range slots_130[] = {
    {0, 408}, {500, 504}, {511, 516}, {527, 528}, {532, 534}, {536, 544}, {0, 0}
};
static const slot_range slots_144[] = {
    {0, 410}, {411, 416}, {468, 477}, {500, 520}, {527, 528}, {531, 545}, {0, 0}
};

static const unstable_layout *supported_unstable(const char field[32]) {
    /* The footer selects the table. Some entrypoints pass a minimum API
       instead of the build tag, including the old header default v1.2.0.
       Accept those exact pairs only. */
    static const unstable_layout layouts[] = {
        {"v1.3.0", "v1.2.0", slots_130},
        {"v1.4.4", "v1.2.0", slots_144},
        {"v1.5.2", NULL, NULL},
        {"v1.5.3", NULL, NULL},
        {"v1.5.4", "v1.0.0", NULL},
        {"v1.5.5", NULL, NULL},
        {"v1.5.6", NULL, NULL},
    };
    for (size_t i = 0; i < sizeof(layouts) / sizeof(*layouts); ++i)
        if (matches(field, layouts[i].version)) return &layouts[i];
    return NULL;
}

/* Keep the adapter's own calls on the complete table. Only the extension
   receives the compact 428- or 459-slot layout, valid until dlclose. */
static bool legacy_table(module *m, char *error) {
    if (!m->unstable || !m->unstable->ranges) return true;
    m->legacy_api = calloc(1, sizeof(m->api));
    if (!m->legacy_api) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB C API table");
        return false;
    }
    const size_t width = sizeof(void (*)(void));
    unsigned char *out = m->legacy_api;
    for (const slot_range *r = m->unstable->ranges; r->end; ++r) {
        size_t bytes = (r->end - r->first) * width;
        memcpy(out, (unsigned char *)&m->api + r->first * width, bytes);
        out += bytes;
    }
    return true;
}

static bool metadata(module *m, const char *path, char *error, bool catalog) {
    char fields[8][32];
    FILE *file = fopen(path, "rb");
    if (!file) {
        snprintf(error, IB_ERROR_SIZE, "cannot open DuckDB extension: %s", path);
        return false;
    }
    bool read_ok = !fseek(file, -512, SEEK_END) && fread(fields, 1, sizeof(fields), file) == sizeof(fields);
    fclose(file);
    if (!read_ok || !matches(fields[7], "4")) {
        snprintf(error, IB_ERROR_SIZE, "invalid DuckDB extension metadata");
        return false;
    }
    if (matches(fields[3], "C_STRUCT_UNSTABLE")) {
        m->unstable = supported_unstable(fields[5]);
        if (!m->unstable) {
            snprintf(error, IB_ERROR_SIZE, "unsupported DuckDB unstable C API version %.32s", fields[5]);
            return false;
        }
    } else if (!matches(fields[3], "C_STRUCT")) {
        snprintf(error, IB_ERROR_SIZE, "expected DuckDB C_STRUCT or legacy C_STRUCT_UNSTABLE extension");
        return false;
    } else if (!memchr(fields[5], 0, 32) || !matches(fields[5], fields[5]) || !supported_stable(fields[5])) {
        snprintf(error, IB_ERROR_SIZE, "unsupported DuckDB C API version %.32s", fields[5]);
        return false;
    }
    if (!matches(fields[6], PLATFORM)) {
        snprintf(error, IB_ERROR_SIZE, "expected DuckDB platform " PLATFORM ", got %.32s", fields[6]);
        return false;
    }
    /* This release's bundled core faults while retaining the host database.
       Reject it before dlopen. A C_STRUCT footer alone cannot guarantee that
       an initializer treats the public database handle as opaque. */
    if (!m->unstable && !strcmp(m->name, "duckflight") && matches(fields[4], "v0.2.7") &&
        matches(fields[5], "v1.5.6")) {
        snprintf(error, IB_ERROR_SIZE,
                 "duckflight v0.2.7: bundled core crashes during initialization with an opaque DuckDB database handle");
        return false;
    }
    /* The stable footer identifies the Rust handshake, not the C++ ABI of
       the registration shim. This release also checks library_version()
       before requesting its database. Keep all other C handles opaque. */
    if (!strcmp(m->name, "semantic_views")) {
        if (m->unstable || !matches(fields[4], "v0.22.2") || !matches(fields[5], "v1.5.6")) {
            snprintf(error, IB_ERROR_SIZE, "unsupported semantic_views catalog ABI");
            return false;
        }
        if (!catalog) {
            snprintf(error, IB_ERROR_SIZE, "semantic_views needs the C++ catalog worker: "
                     "use duckcpp.so=capi:/path/to/duckv1.so=/path/to/semantic_views.duckdb_extension");
            return false;
        }
    } else if (catalog) {
        snprintf(error, IB_ERROR_SIZE, "unexpected C v1 catalog package");
        return false;
    }
    memcpy(m->version, fields[4][0] ? fields[4] : fields[5], 32);
    return true;
}

/* A pure alias can delegate to a different DuckDB ABI. Its adapter owns
   the complete function and type tables until the alias is closed. */
static bool load_dependency(module *m, char *spec, int mode, const ib_host *host, char *error) {
    char *path = strchr(spec, '=');
    if (!path) goto invalid;
    *path++ = 0;
    const char *base = strrchr(path, '/');
    const char *suffix = strrchr(path, '.');
    if (!strchr(spec, '/') || spec[0] == '@' || !strncmp(spec, "//", 2) || strstr(spec, "://") ||
        !base || path[0] == '@' || !strncmp(path, "adapter:", 8) || !strncmp(path, "//", 2) || strstr(path, "://") ||
        !suffix || suffix <= base + 1 || strcmp(suffix, ".duckdb_extension")) goto invalid;
    ++base;
    size_t n = suffix - base;
    if (n >= sizeof(m->name) || strspn(base, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != n)
        goto invalid;
    if (strlen(m->name) == n && !strncasecmp(base, m->name, n)) {
        snprintf(error, IB_ERROR_SIZE, "duplicate DuckDB alias and dependency name");
        return false;
    }
    m->adapter = dlopen(spec, mode);
    if (!m->adapter) {
        snprintf(error, IB_ERROR_SIZE, "cannot load DuckDB dependency adapter: %s", dlerror());
        return false;
    }
    typedef const ib_extension *(*init_fn)(uint64_t, const char *, char *, const ib_host *);
    init_fn init = (init_fn)dlsym(m->adapter, "iceblood_extension_init_host_v1");
    if (!init) {
        snprintf(error, IB_ERROR_SIZE, "missing Iceblood dependency adapter entry point");
        return false;
    }
    const ib_extension *ext = init(IB_ABI_V1, path, error, host);
    if (!ext) {
        error[IB_ERROR_SIZE - 1] = 0;
        if (!*error) snprintf(error, IB_ERROR_SIZE, "DuckDB dependency initialization failed");
        return false;
    }
    if (ext->abi != IB_ABI_V1 || (ext->size != sizeof(*ext) && ext->size != sizeof(ib_extension_with_types))) {
        snprintf(error, IB_ERROR_SIZE, "incompatible DuckDB dependency descriptor");
        return false;
    }
    m->dependency = ext;
    if (!ext->name || strncasecmp(ext->name, base, n) || ext->name[n] ||
        !ext->functions || !ext->count || ext->count > 65535) {
        snprintf(error, IB_ERROR_SIZE, "invalid DuckDB dependency descriptor");
        return false;
    }
    return true;
invalid:
    snprintf(error, IB_ERROR_SIZE, "expected adapter:/path/to/adapter.so=/path/to/package.duckdb_extension");
    return false;
}

static bool load(module *m, const char *path, const ib_host *host, char *error, bool worker,
                 void *catalog) {
    const char *dependency = NULL;
    if (path && !strncmp(path, "adapter:", 8)) {
        dependency = path + 8;
        const char *separator = ".duckdb_extension;";
        const char *end = strstr(dependency, separator);
        if (!end || strstr(end + strlen(separator), separator)) {
            snprintf(error, IB_ERROR_SIZE, "expected one DuckDB dependency followed by one alias");
            return false;
        }
        path = end + strlen(separator);
    }
    const char *base = path ? strrchr(path, '/') : NULL;
    if (!base || path[0] == '@' || !strncmp(path, "//", 2) || strstr(path, "://")) {
        snprintf(error, IB_ERROR_SIZE, "expected an explicit DuckDB extension path such as ./example.duckdb_extension");
        return false;
    }
    ++base;
    const char *suffix = strrchr(base, '.');
    if (!suffix || suffix == base || (size_t)(suffix - base) >= sizeof(m->name)) {
        snprintf(error, IB_ERROR_SIZE, "invalid DuckDB extension filename");
        return false;
    }
    memcpy(m->name, base, suffix - base);
    if (strcmp(suffix, ".duckdb_extension")) {
        snprintf(error, IB_ERROR_SIZE, "expected a packaged .duckdb_extension file");
        return false;
    }
    if (!metadata(m, path, error, catalog != NULL)) return false;
    if (catalog && dependency) {
        snprintf(error, IB_ERROR_SIZE, "C v1 catalog worker requires a standalone package");
        return false;
    }

    int mode = RTLD_NOW | RTLD_LOCAL;
#ifdef RTLD_DEEPBIND
    /* Keep the shim's statically linked C++ methods local to its package. */
    if (catalog) mode |= RTLD_DEEPBIND;
#endif
#ifdef RTLD_FIRST
    mode |= RTLD_FIRST;
#endif
    if (dependency) {
        char *spec = strndup(dependency, path - dependency - 1);
        if (!spec) {
            snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB dependency path");
            return false;
        }
        bool ok = load_dependency(m, spec, mode, host, error);
        free(spec);
        if (!ok) return false;
    }
    if (!strcmp(m->name, "quackformers") && !quackformers_runtime(worker, error)) return false;
    if (!strcmp(m->name, "python_udf")) {
        if (!python_runtime(error)) return false;
#ifdef RTLD_NODELETE
        // The interpreter can still refer to the package after dlclose.
        mode |= RTLD_NODELETE;
#endif
    }
    m->library = dlopen(path, mode);
    if (!m->library) {
        snprintf(error, IB_ERROR_SIZE, "cannot load DuckDB extension: %s", dlerror());
        return false;
    }
    char symbol[sizeof(m->name) + sizeof("_init_c_api")];
    snprintf(symbol, sizeof(symbol), "%s_init_c_api", m->name);
    typedef bool (*entry_fn)(duckdb_extension_info, struct duckdb_extension_access *);
    entry_fn entry = (entry_fn)dlsym(m->library, symbol);
    if (!entry) {
        snprintf(error, IB_ERROR_SIZE, "missing DuckDB C v1 entry point %s", symbol);
        return false;
    }

    fill_api(&m->api);
    if (!legacy_table(m, error)) return false;
    m->config.api = &m->api;
    m->tail = &m->registered;
    m->config.owner = m;
    m->replacements.config = &m->config;
    struct duckdb_extension_access access = {extension_error, get_database, get_api};
    module *previous_module = loading;
    loading = m;
    ib_duck_scope previous_error = ib_duck_enter(error, &m->config);
    m->database.internal_ptr = catalog;
    bool ok = entry(&m->info, &access);
    m->database.internal_ptr = NULL;
    if (!ok) ib_duck_error("DuckDB extension initialization failed");
    if (m->replacements.first) ++m->desc.base.count;
    m->desc.base.count += m->copies.count + m->config.count;
    if (m->desc.base.count > 65535) ib_duck_error("too many DuckDB functions");
    if (m->dependency && (!m->alias_loaded || m->desc.base.count || m->skipped))
        ib_duck_error("expected a DuckDB alias that loads only the supplied dependency");
    if (!m->requested || (!m->desc.base.count && !m->alias_loaded && !m->executed_sql && !catalog))
        ib_duck_error("DuckDB extension registered no supported functions");
    loading = previous_module;
    if (!ib_duck_leave(previous_error)) return false;

    if (m->dependency) {
        const ib_extension *ext = m->dependency;
        m->desc.base.count = ext->count;
        m->desc.base.functions = ext->functions;
        m->desc.base.size = ext->size;
        if (ext->size == sizeof(ib_extension_with_types)) {
            const ib_extension_with_types *typed = (const ib_extension_with_types *)ext;
            m->desc.type_count = typed->type_count;
            m->desc.types = typed->types;
        }
        return true;
    }

    /* A SQL-only package leaves the host to check its committed macros.
       The catalog worker instead checks the published C++ registrations. */
    if (!m->desc.base.count) return true;
    m->functions = calloc(m->desc.base.count, sizeof(*m->functions));
    if (!m->functions) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB extension descriptors");
        return false;
    }
    size_t i = 0;
    for (definition *d = m->registered; d; d = d->next) {
        // Preserve scalar null propagation on the original definition.
        m->functions[i] = d->fn.desc;
        if (d->fn.desc.kind == IB_CAST) {
            m->functions[++i] = d->fn.desc;
            m->functions[i].kind = IB_TRY_CAST;
            m->functions[i].scalar = try_cast;
        } else {
            m->functions[i].flags |= IB_QUALIFY_ON_CONFLICT;
            if (d->fn.desc.kind != IB_TABLE) m->functions[i].flags |= IB_CALLED_ON_NULL;
        }
        ++i;
    }
    if (m->replacements.first) m->functions[i++] = ib_duck_replacements_function(&m->replacements, m->name);
    ib_duck_copy_functions(&m->copies, m->functions + i);
    ib_duck_config_functions(&m->config, m->functions + i + m->copies.count);
    m->desc.base.functions = m->functions;
    if (m->registry.count) {
        m->desc.base.size = sizeof(m->desc);
        m->desc.type_count = m->registry.count;
        m->desc.types = m->registry.types;
    }
    return true;
}

static const ib_extension *initialize(
    uint64_t abi, const char *config, char error[IB_ERROR_SIZE], const ib_host *host, bool worker,
    void *catalog, const ib_extension **keepalive) {
    if (abi != IB_ABI_V1) {
        snprintf(error, IB_ERROR_SIZE, "unsupported Iceblood extension ABI");
        return NULL;
    }
    module *m = calloc(1, sizeof(*m));
    if (!m) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB extension");
        return NULL;
    }
    if (host && host->size >= offsetof(ib_host, extract))
        memcpy(&m->host, host, host->size >= sizeof(ib_host) ? sizeof(ib_host) : offsetof(ib_host, extract));
    m->desc.base = (ib_extension){.abi = abi, .size = sizeof(ib_extension), .name = m->name,
                             .version = m->version, .user = m, .close = close_module};
    /* Catalog definitions can own destructors in the package even if
       registration fails. The worker drops them before closing the adapter. */
    if (keepalive) *keepalive = &m->desc.base;
    if (!load(m, config, host, error, worker, catalog)) {
        if (!keepalive) close_module(m);
        return NULL;
    }
    return &m->desc.base;
}

DUCKDB_EXTENSION_API const ib_extension *iceblood_duckdb_v1_catalog_init(
    uint64_t abi, const char *config, char error[IB_ERROR_SIZE], const ib_host *host,
    void *catalog, const ib_extension **keepalive) {
    if (!catalog || !keepalive) {
        snprintf(error, IB_ERROR_SIZE, "missing worker catalog or owner");
        return NULL;
    }
    return initialize(abi, config, error, host, true, catalog, keepalive);
}

DUCKDB_EXTENSION_API const ib_extension *iceblood_duckdb_v1_worker_init(
    uint64_t abi, const char *config, char error[IB_ERROR_SIZE], const ib_host *host) {
    return initialize(abi, config, error, host, true, NULL, NULL);
}

DUCKDB_EXTENSION_API const ib_extension *iceblood_extension_init_host_v1(
    uint64_t abi, const char *config, char error[IB_ERROR_SIZE], const ib_host *host) {
    return initialize(abi, config, error, host, false, NULL, NULL);
}

DUCKDB_EXTENSION_API const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config,
                                                                   char error[IB_ERROR_SIZE]) {
    return iceblood_extension_init_host_v1(abi, config, error, NULL);
}
