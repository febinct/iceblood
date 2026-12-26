// Bind once for planning and again for each cursor. The host compares both
// result schemas before it calls the cursor's first exec callback.
#include "tables.h"
#include "types.h"
#include "vectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OK DUCKDB_V2_ERROR_NONE
typedef duckdb_v2_function_bind_info_handle bind_handle;
typedef duckdb_v2_table_function_bind_info_handle result_handle;
typedef duckdb_v2_table_function_init_global_info_handle global_handle;
typedef duckdb_v2_table_function_init_local_info_handle local_handle;

typedef struct {
    ib_duck_table *table;
    duckdb_v2_opaque bind, global, local;
    ib_registry registry;
    ib_field columns[1024];
    logical *types[1024];
    idx_t count;
    duckdb_v2_data_chunk_handle chunk;
    idx_t offset;
} cursor;

typedef struct {
    cursor *scan;
    const ib_vector *args;
    uint64_t present;
    const ib_registry *types;
} bind_input;

static void release(duckdb_v2_opaque data) {
    if (data.destroy) data.destroy(data.ptr);
}

static DUCKDB_V2_ERROR take(duckdb_v2_opaque *dest, duckdb_v2_opaque *src, error_handle *err) {
    if (!dest || !src) return ib_duck_error(err, "invalid DuckDB table state");
    release(*dest);
    *dest = *src;
    *src = (duckdb_v2_opaque){0};
    return OK;
}

static DUCKDB_V2_ERROR function_bind_set_bind_data(bind_handle info, duckdb_v2_opaque *data, error_handle *err) {
    bind_input *in = info ? info->internal_ptr : NULL;
    return take(in ? &in->scan->bind : NULL, data, err);
}

static DUCKDB_V2_ERROR function_bind_get_user_data(bind_handle info, void **data, error_handle *err) {
    bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !data) return ib_duck_error(err, "invalid DuckDB table bind handle or user data output");
    *data = in->scan->table->fn->user.ptr;
    return OK;
}

static DUCKDB_V2_ERROR function_bind_get_arg_count(bind_handle info, idx_t *fixed, idx_t *variadic,
                                                   idx_t *named, idx_t *kwargs, error_handle *err) {
    bind_input *in = info ? info->internal_ptr : NULL;
    if (!in) return ib_duck_error(err, "invalid DuckDB table bind handle");
    ib_duck_table *table = in->scan->table;
    if (fixed) *fixed = table->desc.positional;
    if (named) *named = table->fn->desc.argc - table->desc.positional;
    if (variadic) *variadic = 0;
    if (kwargs) *kwargs = 0;
    return OK;
}

static DUCKDB_V2_ERROR function_bind_get_arg_index(bind_handle info, const duckdb_v2_identifier_t *name,
                                                   idx_t *index, bool *found, error_handle *err) {
    bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !name || !index || !found || !ib_duck_utf8(name->ptr, name->len))
        return ib_duck_error(err, "invalid DuckDB table parameter lookup");
    ib_duck_table *table = in->scan->table;
    *found = false;
    for (idx_t i = table->positional_only; i < table->fn->desc.argc; ++i) {
        if (ib_duck_same_identifier(table->parameters[i], *name)) {
            *index = i;
            *found = true;
            break;
        }
    }
    return OK;
}

static DUCKDB_V2_ERROR function_bind_get_arg_name(bind_handle info, idx_t index,
                                                  duckdb_v2_identifier_t *name, error_handle *err) {
    bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !name || index >= in->scan->table->fn->desc.argc)
        return ib_duck_error(err, "invalid DuckDB table argument index or name output");
    *name = in->scan->table->parameters[index];
    return OK;
}

static DUCKDB_V2_ERROR function_bind_get_arg_type(bind_handle info, idx_t index,
                                                  duckdb_v2_logical_type_handle *type, error_handle *err) {
    bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !type || index >= in->scan->table->fn->desc.argc)
        return ib_duck_error(err, "invalid DuckDB table argument index or type output");
    ib_duck_function *fn = in->scan->table->fn;
    if (fn->desc.args[index] == IB_ANY && !(in->present & (UINT64_C(1) << index))) {
        return ib_value_type(in->scan->table->defaults[index], type, err);
    }
    logical *t = ib_argument(fn, in->types, index, &in->args[index]);
    *type = t ? &t->handle : NULL;
    return *type ? OK : ib_duck_error(err, "cannot copy DuckDB table argument type");
}

static DUCKDB_V2_ERROR function_bind_get_arg_value(bind_handle info, idx_t index,
                                                   duckdb_v2_value_handle *value, error_handle *err) {
    bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !value || index >= in->scan->table->fn->desc.argc)
        return ib_duck_error(err, "invalid DuckDB table argument index or value output");
    ib_duck_table *table = in->scan->table;
    if (in->present & (UINT64_C(1) << index)) {
        logical *t = ib_argument(table->fn, in->types, index, &in->args[index]);
        *value = ib_duck_value(t, &in->args[index]);
        ib_release(t);
    } else *value = ib_duck_value_copy(table->defaults[index]);
    return *value ? OK : ib_duck_error(err, "cannot copy DuckDB table argument");
}

static DUCKDB_V2_ERROR bind_add_result_column(result_handle info, const duckdb_v2_identifier_t *name,
                                              duckdb_v2_logical_type_handle type, error_handle *err) {
    cursor *scan = info ? info->internal_ptr : NULL;
    if (!scan || !type || !name || !name->len || name->len >= 4096 ||
        !ib_duck_utf8(name->ptr, name->len) || memchr(name->ptr, 0, name->len))
        return ib_duck_unsupported(err, "invalid DuckDB table column");
    if (scan->count == sizeof(scan->columns) / sizeof(scan->columns[0]))
        return ib_duck_unsupported(err, "too many DuckDB table columns");
    uint64_t tag = ib_duck_type_id(&scan->registry, type);
    if (!tag) return ib_duck_unsupported(err, "unsupported DuckDB table column type");
    char *copy = malloc(name->len + 1);
    if (!copy) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot copy table column name");
    memcpy(copy, name->ptr, name->len);
    copy[name->len] = 0;
    scan->types[scan->count] = ib_retain(ib_logical(type));
    scan->columns[scan->count++] = (ib_field){copy, tag};
    return OK;
}

// A cursor uses a single worker and reads until EOF, irrespective of estimates.
static DUCKDB_V2_ERROR bind_set_cardinality(result_handle info, idx_t count, bool exact, error_handle *err) {
    (void)count;
    (void)exact;
    return info ? OK : ib_duck_error(err, "invalid DuckDB table bind result");
}

static DUCKDB_V2_ERROR bind_set_order_preservation(result_handle info, DUCKDB_V2_ORDER_PRESERVATION order,
                                                   error_handle *err) {
    if (!info) return ib_duck_error(err, "invalid DuckDB table bind result");
    if (order != DUCKDB_V2_ORDER_PRESERVATION_NO_ORDER && order != DUCKDB_V2_ORDER_PRESERVATION_INSERTION_ORDER &&
        order != DUCKDB_V2_ORDER_PRESERVATION_FIXED_ORDER)
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid DuckDB order preservation");
    return OK;
}

static DUCKDB_V2_ERROR init_global_set_max_threads(global_handle info, idx_t threads, error_handle *err) {
    if (!info || !threads) return ib_duck_error(err, "invalid DuckDB table handle or thread limit");
    return OK;
}

static DUCKDB_V2_ERROR init_global_set_global_state(global_handle info, duckdb_v2_opaque *data, error_handle *err) {
    cursor *scan = info ? info->internal_ptr : NULL;
    return take(scan ? &scan->global : NULL, data, err);
}

static DUCKDB_V2_ERROR init_local_set_local_state(local_handle info, duckdb_v2_opaque *data, error_handle *err) {
    cursor *scan = info ? info->internal_ptr : NULL;
    return take(scan ? &scan->local : NULL, data, err);
}

#define COMMON_GETTERS(X, phase) \
    X(phase, user_data, void *, scan->table->fn->user.ptr) \
    X(phase, bind_data, void *, scan->bind.ptr) \
    X(phase, column_count, idx_t, scan->count)

#define TABLE_GETTERS(X) \
    COMMON_GETTERS(X, init_global) \
    COMMON_GETTERS(X, init_local) \
    COMMON_GETTERS(X, exec) \
    X(init_local, global_state, void *, scan->global.ptr) \
    X(exec, global_state, void *, scan->global.ptr) \
    X(exec, local_state, void *, scan->local.ptr) \
    X(exec, output_chunk, duckdb_v2_data_chunk_handle, scan->chunk)

#define GETTER(phase, name, type, value) \
    static DUCKDB_V2_ERROR phase##_get_##name(duckdb_v2_table_function_##phase##_info_handle info, \
                                              type *out, error_handle *err) { \
        cursor *scan = info ? info->internal_ptr : NULL; \
        if (!scan || !out) return ib_duck_error(err, "invalid table " #phase " " #name " argument"); \
        *out = (value); \
        return OK; \
    }
TABLE_GETTERS(GETTER)

#define COLUMN_INDEX(phase) \
    static DUCKDB_V2_ERROR phase##_get_column_index(duckdb_v2_table_function_##phase##_info_handle info, \
                                                    idx_t index, idx_t *out, error_handle *err) { \
        cursor *scan = info ? info->internal_ptr : NULL; \
        if (!scan || !out || index >= scan->count) return ib_duck_error(err, "invalid table column index"); \
        *out = index; \
        return OK; \
    }
COLUMN_INDEX(init_global)
COLUMN_INDEX(init_local)
COLUMN_INDEX(exec)

static void close_cursor(void *ptr) {
    cursor *scan = ptr;
    ib_duck_free_chunk(scan->chunk);
    release(scan->local);
    release(scan->global);
    release(scan->bind);
    for (idx_t i = 0; i < scan->count; ++i) {
        ib_release(scan->types[i]);
        free((void *)scan->columns[i].name);
    }
    ib_registry_clear(&scan->registry);
    free(scan);
}

static cursor *bind_table(ib_call *call) {
    ib_duck_table *table = call->user;
    uint64_t present = *(const uint64_t *)call->other;
    for (idx_t i = table->desc.positional; i < table->fn->desc.argc; ++i) {
        if (!(present & (UINT64_C(1) << i)) && !table->defaults[i]) {
            snprintf(call->error, IB_ERROR_SIZE, "missing required DuckDB table argument %.200s", table->names[i]);
            return NULL;
        }
    }
    cursor *scan = calloc(1, sizeof(*scan));
    if (!scan) {
        snprintf(call->error, IB_ERROR_SIZE, "cannot allocate DuckDB table cursor");
        return NULL;
    }
    scan->table = table;
    ib_registry view;
    bind_input input = {scan, call->args, present, ib_input_types(table->fn, call, &view)};
    if (!input.types) {
        close_cursor(scan);
        return NULL;
    }
    struct _duckdb_v2_function_bind_info info = {&input};
    struct _duckdb_v2_table_function_bind_info result = {scan};
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    table->bind(&info, &result, table->fn->context, &err);
    if (!ib_duck_finish(call, &err)) {
        close_cursor(scan);
        return NULL;
    }
    if (!scan->count) {
        snprintf(call->error, IB_ERROR_SIZE, "DuckDB table bind returned no columns");
        close_cursor(scan);
        return NULL;
    }
    *(ib_table_schema *)call->out = (ib_table_schema){scan->count, scan->columns,
                                                      scan->registry.count, scan->registry.types};
    return scan;
}

static int32_t describe(ib_call *call) {
    cursor *scan = bind_table(call);
    if (!scan) return 0;
    call->owner = scan;
    call->release = close_cursor;
    return 1;
}

static int32_t init(ib_call *call) {
    cursor *scan = bind_table(call);
    if (!scan) return 0;
    ib_duck_table *table = scan->table;
    if (table->init_global) {
        struct _duckdb_v2_table_function_init_global_info info = {scan};
        ib_duck_error_slot slot = {0};
        error_handle err = ib_duck_begin(&slot);
        table->init_global(&info, table->fn->context, &err);
        if (!ib_duck_finish(call, &err)) goto fail;
    }
    if (table->init_local) {
        struct _duckdb_v2_table_function_init_local_info info = {scan};
        ib_duck_error_slot slot = {0};
        error_handle err = ib_duck_begin(&slot);
        table->init_local(&info, table->fn->context, &err);
        if (!ib_duck_finish(call, &err)) goto fail;
    }
    *(cursor **)call->state = scan;
    return 1;
fail:
    close_cursor(scan);
    return 0;
}

static int32_t next(ib_call *call) {
    cursor *scan = *(cursor **)call->state;
    if (!scan->chunk || scan->offset == ib_duck_chunk_size(scan->chunk)) {
        ib_duck_free_chunk(scan->chunk);
        scan->chunk = NULL;
        scan->offset = 0;
        if (!ib_duck_table_chunk(call, &scan->registry, scan->columns, scan->types, scan->count, &scan->chunk)) return 0;
        struct _duckdb_v2_table_function_exec_info info = {scan};
        ib_duck_error_slot slot = {0};
        error_handle err = ib_duck_begin(&slot);
        scan->table->exec(&info, scan->table->fn->context, &err);
        if (!ib_duck_finish(call, &err)) return 0;
    }
    // LIMIT can reduce the host capacity below a single DuckDB chunk.
    idx_t remaining = ib_duck_chunk_size(scan->chunk) - scan->offset;
    if (call->count > remaining) call->count = remaining;
    if (call->count && !ib_duck_table_store(call, scan->chunk, scan->offset)) return 0;
    scan->offset += call->count;
    return 1;
}

static int32_t destroy(ib_call *call) {
    close_cursor(*(cursor **)call->state);
    return 1;
}

DUCKDB_V2_ERROR ib_duck_table_prepare(ib_duck_table *table, ib_duck_function *fn,
                                       const duckdb_v2_identifier_t *parameters, error_handle *err) {
    if (!table->bind || !table->exec || fn->desc.result)
        return ib_duck_error(err, "DuckDB table requires bind and exec callbacks and no declared return type");
    if (table->partitioning && !table->partition_data)
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "partitioning requires a partition data callback");
    table->fn = fn;
    table->parameters = parameters;
    table->desc.user = table;
    bool standard_default = false;
    for (idx_t i = 0; i < fn->desc.argc; ++i) {
        if (i >= table->positional_only) {
            table->desc.names = table->names;
            table->names[i] = parameters[i].ptr;
        }
        if (table->defaults[i]) table->desc.optional |= UINT64_C(1) << i;
        if (i >= table->desc.positional) continue;
        if (table->defaults[i]) {
            if (i >= table->positional_only) standard_default = true;
        } else if (standard_default) {
            return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "required DuckDB parameter follows a default");
        }
    }
    fn->desc.flags = IB_DYNAMIC_SCHEMA;
    fn->desc.user = &table->desc;
    fn->desc.scalar = describe;
    fn->desc.state_size = sizeof(cursor *);
    fn->desc.init = init;
    fn->desc.update = next;
    fn->desc.destroy = destroy;
    return OK;
}

void ib_duck_tables_api(duckdb_ext_api_v2 *api) {
#define BIND(name) api->duckdb_v2_function_bind_##name = function_bind_##name
    BIND(get_user_data);
    BIND(set_bind_data);
    BIND(get_arg_count);
    BIND(get_arg_type);
    BIND(get_arg_value);
    BIND(get_arg_name);
    BIND(get_arg_index);
#define TABLE(name) api->duckdb_v2_table_function_##name = name
    TABLE(bind_add_result_column);
    TABLE(bind_set_cardinality);
    TABLE(bind_set_order_preservation);
    TABLE(init_global_set_max_threads);
    TABLE(init_global_set_global_state);
    TABLE(init_local_set_local_state);
    TABLE(init_global_get_column_index);
    TABLE(init_local_get_column_index);
    TABLE(exec_get_column_index);
#define INSTALL(phase, name, type, value) TABLE(phase##_get_##name);
    TABLE_GETTERS(INSTALL)
}
