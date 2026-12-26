// Bind once for planning and again for each cursor. The host compares both
// result schemas before it calls the cursor's first exec callback.
#include "tables.h"
#include "callbacks.h"
#include "config.h"
#include "files.h"
#include "vectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OK DUCKDB_V2_ERROR_NONE
typedef duckdb_v2_table_function_bind_info_handle result_handle;
typedef duckdb_v2_table_function_init_global_info_handle global_handle;
typedef duckdb_v2_table_function_init_local_info_handle local_handle;

typedef struct {
    ib_string *paths;
    size_t size, capacity, current;
    value_handle params[IB_MAX_DYNAMIC_ARGS];
} file_set;

typedef struct attribute {
    struct attribute *next;
    char *key;
    idx_t column, depth, path[32];
    value_handle value;
} attribute;

typedef struct {
    ib_duck_table *table;
    bool claimed;
    file_set *files;
    attribute *metadata;
    duckdb_v2_opaque bind, global, local;
    ib_registry registry;
    ib_field columns[1024];
    logical *types[1024];
    idx_t count;
    duckdb_v2_data_chunk_handle chunk;
    idx_t offset;
} cursor;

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
    return ib_duck_take_data(scan ? &scan->global : NULL, data, err);
}

static DUCKDB_V2_ERROR init_local_set_local_state(local_handle info, duckdb_v2_opaque *data, error_handle *err) {
    cursor *scan = info ? info->internal_ptr : NULL;
    return ib_duck_take_data(scan ? &scan->local : NULL, data, err);
}

#define COMMON_GETTERS(X, phase) \
    X(phase, user_data, void *, scan->table->fn->user.ptr) \
    X(phase, bind_data, void *, scan->bind.ptr) \
    X(phase, column_count, idx_t, scan->count)

#define TABLE_GETTERS(X) \
    COMMON_GETTERS(X, init_global) \
    COMMON_GETTERS(X, init_local) \
    COMMON_GETTERS(X, exec) \
    X(claim_batch, user_data, void *, scan->table->fn->user.ptr) \
    X(claim_batch, bind_data, void *, scan->bind.ptr) \
    X(claim_batch, global_state, void *, scan->global.ptr) \
    X(claim_batch, local_state, void *, scan->local.ptr) \
    X(get_bind_info, user_data, void *, scan->table->fn->user.ptr) \
    X(get_bind_info, bind_data, void *, scan->bind.ptr) \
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

static DUCKDB_V2_ERROR claim_batch_set_claimed(duckdb_v2_table_function_claim_batch_info_handle h,
                                                bool claimed, error_handle *err) {
    if (!h) return ib_duck_error(err, "missing claim batch info");
    ((cursor *)h->internal_ptr)->claimed = claimed;
    return OK;
}

typedef duckdb_v2_table_function_get_bind_info_info_handle metadata_handle;

static DUCKDB_V2_ERROR record(cursor *scan, const duckdb_v2_str *key, idx_t column, const idx_t *path,
                               idx_t depth, value_handle value, error_handle *err) {
    attribute *attr = scan->metadata;
    for (; attr; attr = attr->next) {
        if (key && attr->key && strlen(attr->key) == key->len && !memcmp(attr->key, key->ptr, key->len)) break;
        if (!key && !attr->key && attr->column == column && attr->depth == depth &&
            (!depth || !memcmp(attr->path, path, depth * sizeof(*path)))) break;
    }
    if (!attr) {
        attr = calloc(1, sizeof(*attr));
        if (!attr) return ib_duck_error(err, "cannot allocate reader metadata");
        if (key) {
            attr->key = malloc(key->len + 1);
            if (!attr->key) {
                free(attr);
                return ib_duck_error(err, "cannot copy metadata key");
            }
            memcpy(attr->key, key->ptr, key->len);
            attr->key[key->len] = 0;
        }
        attr->column = column;
        attr->depth = depth;
        if (depth) memcpy(attr->path, path, depth * sizeof(*path));
        attr->next = scan->metadata;
        scan->metadata = attr;
    }
    ib_duck_value_copy(value);
    ib_duck_value_destroy(&attr->value);
    attr->value = value;
    return OK;
}

static DUCKDB_V2_ERROR get_bind_info_set_option(metadata_handle h, duckdb_v2_str *key, value_handle value,
                                                 error_handle *err) {
    if (!h || !key || !key->ptr || !key->len || key->len >= 4096 || memchr(key->ptr, 0, key->len) || !value)
        return ib_duck_error(err, "invalid reader metadata key or value");
    return record(h->internal_ptr, key, 0, NULL, 0, value, err);
}

static DUCKDB_V2_ERROR get_bind_info_set_column_identifier(metadata_handle h, idx_t column, const idx_t *path,
                                                            idx_t depth, value_handle id, error_handle *err) {
    cursor *scan = h ? h->internal_ptr : NULL;
    if (!scan || column >= scan->count || depth > 32 || (depth && !path))
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid reader column path");
    logical *type = scan->types[column];
    for (idx_t i = 0; i < depth; ++i) {
        if (path[i] >= type->count)
            return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid reader child path");
        type = type->fields[path[i]].child;
    }
    type_handle actual;
    DUCKDB_V2_ERROR code = ib_value_type(id, &actual, err);
    if (code) return code;
    uint8_t valid;
    ib_wide data;
    ib_vector v = {0, &data, &valid};
    logical *t = ib_logical(actual);
    bool ok = (t->kind == IB_VARCHAR || t->kind == IB_INTEGER) && ib_duck_value_get(id, t, &v) && valid;
    ib_release(t);
    if (!ok) return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "expected INTEGER or VARCHAR reader identifier");
    return record(scan, NULL, column, path, depth, id, err);
}

static void close_cursor(void *ptr) {
    cursor *scan = ptr;
    ib_duck_free_chunk(scan->chunk);
    ib_duck_release_data(scan->local);
    ib_duck_release_data(scan->global);
    ib_duck_release_data(scan->bind);
    for (idx_t i = 0; i < scan->count; ++i) {
        ib_release(scan->types[i]);
        free((void *)scan->columns[i].name);
    }
    while (scan->metadata) {
        attribute *attr = scan->metadata;
        scan->metadata = attr->next;
        free(attr->key);
        ib_duck_value_destroy(&attr->value);
        free(attr);
    }
    if (scan->files) {
        for (size_t i = 0; i < scan->files->size; ++i) free((void *)scan->files->paths[i].data);
        for (size_t i = 1; i < scan->table->fn->desc.argc; ++i) ib_duck_value_destroy(&scan->files->params[i]);
        free(scan->files->paths);
        free(scan->files);
    }
    ib_registry_clear(&scan->registry);
    free(scan);
}

static void add_path(const duckdb_v2_str *name, void *user, error_handle *err) {
    file_set *files = user;
    if (files->size == files->capacity) {
        if (files->capacity >= 1u << 20) {
            ib_duck_error(err, "too many paths for multi-file scan");
            return;
        }
        size_t capacity = files->capacity ? files->capacity * 2 : 8;
        ib_string *paths = realloc(files->paths, capacity * sizeof(*paths));
        if (!paths) {
            ib_duck_error(err, "cannot allocate path list");
            return;
        }
        files->paths = paths;
        files->capacity = capacity;
    }
    char *copy = malloc(name->len + 1);
    if (!copy) {
        ib_duck_error(err, "cannot copy file path");
        return;
    }
    memcpy(copy, name->ptr, name->len);
    copy[name->len] = 0;
    files->paths[files->size++] = (ib_string){copy, name->len};
}

static int compare_paths(const void *a, const void *b) {
    return strcmp(((const ib_string *)a)->data, ((const ib_string *)b)->data);
}

static DUCKDB_V2_ERROR expand_pattern(cursor *scan, value_handle value, error_handle *err) {
    duckdb_v2_str pattern;
    if (!ib_varchar_param(value, &pattern)) return ib_duck_error(err, "expected non-NULL file path");
    ib_duck_table *table = scan->table;
    duckdb_v2_context_handle ctx = table->fn->context;
    const duckdb_ext_api_v2 *api = ib_duck_settings(ctx->internal_ptr)->api;
    file_set *files = scan->files;
    size_t start = files->size;
    duckdb_v2_file_system_handle fs = ib_duck_file_system(ctx);
    DUCKDB_V2_ERROR code = api->duckdb_v2_file_system_path_glob(fs, &pattern, add_path, files, err);
    if (!code && start == files->size && table->extension) {
        size_t size = pattern.len + strlen(table->extension) + 4;
        char *path = malloc(size);
        if (!path) return ib_duck_error(err, "cannot expand reader path");
        snprintf(path, size, "%.*s/*.%s", (int)pattern.len, pattern.ptr, table->extension);
        duckdb_v2_str directory = {path, strlen(path)};
        code = api->duckdb_v2_file_system_path_glob(fs, &directory, add_path, files, err);
        free(path);
    }
    if (code) return code;
    if (start == files->size) {
        char message[IB_ERROR_SIZE];
        snprintf(message, sizeof(message), "no files matched %.100s path %.*s", table->reader_type,
                 (int)pattern.len, pattern.ptr);
        return ib_duck_fail(err, DUCKDB_V2_ERROR_IO_FILE_NOT_FOUND, message);
    }
    qsort(files->paths + start, files->size - start, sizeof(*files->paths), compare_paths);
    return OK;
}

static DUCKDB_V2_ERROR expand_files(cursor *scan, ib_duck_bind_input *input, error_handle *err) {
    scan->files = calloc(1, sizeof(*scan->files));
    if (!scan->files) return ib_duck_error(err, "cannot allocate multi-file cursor");
    const duckdb_ext_api_v2 *api = ib_duck_settings(input->fn->context->internal_ptr)->api;
    struct _duckdb_v2_function_bind_info h = {input};
    // Keep only the parameter values between files, never the caller's bind frame.
    for (idx_t i = 1; i < input->fn->desc.argc; ++i) {
        DUCKDB_V2_ERROR code = api->duckdb_v2_function_bind_get_arg_value(&h, i, &scan->files->params[i], err);
        if (code) return code;
    }
    value_handle files = NULL;
    DUCKDB_V2_ERROR code = api->duckdb_v2_function_bind_get_arg_value(&h, 0, &files, err);
    if (code) return code;
    if (input->args[0].type == IB_VARCHAR) {
        code = expand_pattern(scan, files, err);
    } else {
        const ib_nested_type *type = ib_registry_get(input->types, input->args[0].type);
        idx_t count = 0;
        if (!type || type->kind != IB_LIST) code = ib_duck_error(err, "expected path or list of file paths");
        if (!code) code = api->duckdb_v2_value_get_child_count(files, &count, err);
        if (!code && !count) code = ib_duck_error(err, "empty file list");
        for (idx_t i = 0; !code && i < count; ++i) {
            value_handle child = NULL;
            code = api->duckdb_v2_value_get_child(files, i, &child, err);
            if (!code) code = expand_pattern(scan, child, err);
            ib_duck_value_destroy(&child);
        }
    }
    ib_duck_value_destroy(&files);
    return code;
}

static bool bind_reader(cursor *scan, ib_duck_bind_input *input, ib_call *call) {
    ib_duck_table *table = scan->table;
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    uint8_t valid = 1;
    ib_vector path = {IB_VARCHAR, NULL, &valid};
    if (table->multi_file) {
        if (!scan->files && expand_files(scan, input, &err)) {
            ib_duck_finish(call, &err);
            return false;
        }
        path.data = &scan->files->paths[scan->files->current];
        *input = (ib_duck_bind_input){table->fn, &path, 1, table->fn->registry, 1, scan->files->params, &scan->bind};
    }
    struct _duckdb_v2_function_bind_info info = {input};
    struct _duckdb_v2_table_function_bind_info result = {scan};
    table->bind(&info, &result, table->fn->context, &err);
    if (!ib_duck_finish(call, &err)) return false;
    if (!scan->count) {
        snprintf(call->error, IB_ERROR_SIZE, "DuckDB table bind returned no columns");
        return false;
    }
    if (table->multi_file && table->get_bind_info) {
        struct _duckdb_v2_table_function_get_bind_info_info metadata = {scan};
        ib_duck_error_slot metadata_slot = {0};
        err = ib_duck_begin(&metadata_slot);
        table->get_bind_info(&metadata, table->fn->context, &err);
        if (!ib_duck_finish(call, &err)) return false;
    }
    return true;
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
    ib_duck_bind_input input = {table->fn, call->args, present, ib_input_types(table->fn, call, &view),
                                table->desc.positional, table->defaults, &scan->bind};
    if (!input.types || !bind_reader(scan, &input, call)) {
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

static bool start_reader(ib_call *call, cursor *scan) {
    ib_duck_table *table = scan->table;
    if (table->init_global) {
        struct _duckdb_v2_table_function_init_global_info info = {scan};
        ib_duck_error_slot slot = {0};
        error_handle err = ib_duck_begin(&slot);
        table->init_global(&info, table->fn->context, &err);
        if (!ib_duck_finish(call, &err)) return false;
    }
    if (table->init_local) {
        struct _duckdb_v2_table_function_init_local_info info = {scan};
        ib_duck_error_slot slot = {0};
        error_handle err = ib_duck_begin(&slot);
        table->init_local(&info, table->fn->context, &err);
        if (!ib_duck_finish(call, &err)) return false;
    }
    return true;
}

static int32_t init(ib_call *call) {
    cursor *scan = bind_table(call);
    if (!scan) return 0;
    if (!start_reader(call, scan)) {
        close_cursor(scan);
        return 0;
    }
    *(cursor **)call->state = scan;
    return 1;
}

static bool same_identifiers(const cursor *a, const cursor *b) {
    const duckdb_ext_api_v2 *api = ib_duck_settings(a->table->fn->context->internal_ptr)->api;
    size_t count = 0;
    for (attribute *p = b->metadata; p; p = p->next) {
        if (!p->key) ++count;
    }
    for (attribute *p = a->metadata; p; p = p->next) {
        if (p->key) continue;
        attribute *q = b->metadata;
        while (q && (q->key || q->column != p->column || q->depth != p->depth ||
                     memcmp(p->path, q->path, p->depth * sizeof(*p->path)))) q = q->next;
        if (!q) return false;
        --count;
        duckdb_v2_str x, y;
        if (ib_varchar_param(p->value, &x)) {
            if (!ib_varchar_param(q->value, &y) || !ib_duck_same_identifier(x, y)) return false;
        } else {
            int32_t left, right;
            if (ib_varchar_param(q->value, &y) || api->duckdb_v2_value_get_int(p->value, &left, NULL) ||
                api->duckdb_v2_value_get_int(q->value, &right, NULL) || left != right) return false;
        }
    }
    return count == 0;
}

// A serial reader can stream identical schemas in order. Refuse changes
// instead of crossing columns or interpreting data with the previous type.
static bool advance(ib_call *call, cursor *old) {
    cursor *scan = calloc(1, sizeof(*scan));
    if (!scan) {
        snprintf(call->error, IB_ERROR_SIZE, "cannot allocate multi-file cursor");
        return false;
    }
    scan->table = old->table;
    scan->files = old->files;
    old->files = NULL;
    ++scan->files->current;
    ib_duck_bind_input input;
    if (!bind_reader(scan, &input, call)) goto fail;
    bool equal = scan->count == old->count && same_identifiers(scan, old);
    for (idx_t i = 0; equal && i < scan->count; ++i) {
        equal = !strcmp(scan->columns[i].name, old->columns[i].name) && ib_same_type(scan->types[i], old->types[i]);
    }
    if (!equal) {
        snprintf(call->error, IB_ERROR_SIZE, "multi-file reader requires identical file schemas");
        goto fail;
    }
    if (!start_reader(call, scan)) goto fail;
    close_cursor(old);
    *(cursor **)call->state = scan;
    return true;
fail:
    close_cursor(scan);
    return false;
}

static int32_t next(ib_call *call) {
    cursor *scan = *(cursor **)call->state;
    while (!scan->chunk || scan->offset == ib_duck_chunk_size(scan->chunk)) {
        ib_duck_free_chunk(scan->chunk);
        scan->chunk = NULL;
        scan->offset = 0;
        if (scan->table->claim_batch && !scan->claimed) {
            struct _duckdb_v2_table_function_claim_batch_info claim = {scan};
            ib_duck_error_slot slot = {0};
            error_handle err = ib_duck_begin(&slot);
            scan->table->claim_batch(&claim, scan->table->fn->context, &err);
            if (!ib_duck_finish(call, &err)) return 0;
        }
        if (!scan->table->claim_batch || scan->claimed) {
            if (!ib_duck_table_chunk(call, &scan->registry, scan->columns, scan->types, scan->count, &scan->chunk)) return 0;
            struct _duckdb_v2_table_function_exec_info info = {scan};
            ib_duck_error_slot slot = {0};
            error_handle err = ib_duck_begin(&slot);
            scan->table->exec(&info, scan->table->fn->context, &err);
            if (!ib_duck_finish(call, &err)) return 0;
            if (ib_duck_chunk_size(scan->chunk)) break;
            if (scan->claimed) {
                scan->claimed = false;
                continue;
            }
        }
        if (!scan->files || scan->files->current + 1 == scan->files->size) {
            call->count = 0;
            return 1;
        }
        if (!advance(call, scan)) return 0;
        scan = *(cursor **)call->state;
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
#define TABLE(name) api->duckdb_v2_table_function_##name = name
    TABLE(claim_batch_set_claimed);
    TABLE(get_bind_info_set_column_identifier);
    TABLE(get_bind_info_set_option);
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
