// COPY-only fixture. Store a single BIGINT column, reserving INT64_MIN for NULL.
#define DUCKDB_EXTENSION_NAME duck_copy
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 2
#define DUCKDB_EXTENSION_API_VERSION_MINOR 0
#define DUCKDB_EXTENSION_API_VERSION_PATCH 1
#include <duckdb_extension_v2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

DUCKDB_EXTENSION_EXTERN

typedef duckdb_v2_error_info_handle *error_slot;
#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) return; } while (0)
#define REQUIRE(test, msg) do { if (!(test)) return fail(err, msg); } while (0)
static atomic_int live, batches, finishes;
static const char format[] = "checkcopy";

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

static void close_format(void *user) {
    fprintf(stderr, "%s close: %d live, %d batches, %d finishes\n", (char *)user,
            atomic_load(&live), atomic_load(&batches), atomic_load(&finishes));
}

static void release(void *p) {
    free(p);
    --live;
}

static void release_file(void *p) {
    fclose(p);
    --live;
}

typedef struct {
    duckdb_v2_logical_type_handle type;
    char path[];
} binding;

static void release_bind(void *p) {
    duckdb_v2_logical_type_destroy(&((binding *)p)->type);
    release(p);
}

static bool equal(duckdb_v2_str s, const char *text) {
    return s.len == strlen(text) && !memcmp(s.ptr, text, s.len);
}

static duckdb_v2_opaque bind_path(duckdb_v2_str path) {
    binding *b = calloc(1, sizeof(*b) + path.len + 1);
    if (!b) abort();
    ++live;
    memcpy(b->path, path.ptr, path.len);
    return (duckdb_v2_opaque){.ptr = b, .destroy = release_bind};
}

static duckdb_v2_opaque open_path(const char *path, const char *mode) {
    FILE *fp = fopen(path, mode);
    if (fp) ++live;
    return (duckdb_v2_opaque){.ptr = fp, .destroy = release_file};
}

static void to_bind(duckdb_v2_copy_to_bind_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    void *user;
    idx_t n;
    duckdb_v2_str path, name, text;
    CALL(copy_to_bind_get_user_data, info, &user);
    CALL(copy_to_bind_get_file_path, info, &path);
    duckdb_v2_opaque data = bind_path(path);
    binding *b = data.ptr;
    CALL(copy_to_bind_set_bind_data, info, &data);
    CALL(copy_to_bind_get_column_count, info, &n);
    REQUIRE(n == 1 && user == format, "bad COPY TO schema");
    CALL(copy_to_bind_get_column_name, info, 0, &name);
    CALL(copy_to_bind_get_column_type, info, 0, &b->type);
    DUCKDB_V2_LOGICAL_TYPE_ID id;
    CALL(logical_type_get_id, b->type, &id);
    REQUIRE(equal(name, "i") && id == DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, "expected i BIGINT");
    CALL(copy_to_bind_get_option_count, info, &n);
    REQUIRE(n == 3, "expected three COPY options");
    CALL(copy_to_bind_get_option_name, info, 0, &name);
    REQUIRE(equal(name, "bare"), "bad bare option name");
    duckdb_v2_value_handle value;
    CALL(copy_to_bind_get_option_value, info, 0, &value);
    bool bare;
    CALL(value_get_bool, value, &bare);
    duckdb_v2_value_destroy(&value);
    CALL(copy_to_bind_get_option_name, info, 1, &name);
    REQUIRE(bare && equal(name, "bias"), "bad COPY options");
    CALL(copy_to_bind_get_option_value, info, 1, &value);
    duckdb_v2_logical_type_handle integer;
    CALL(value_get_logical_type, value, &integer);
    CALL(logical_type_get_id, integer, &id);
    REQUIRE(id == DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, "expected INTEGER bias");
    duckdb_v2_factory_handle factory;
    CALL(context_get_factory, context, &factory);
    duckdb_v2_value_handle wide, narrow;
    CALL(value_cast, factory, value, b->type, &wide);
    duckdb_v2_value_destroy(&value);
    CALL(value_cast, factory, wide, integer, &narrow);
    duckdb_v2_value_destroy(&wide);
    int32_t bias;
    CALL(value_get_int, narrow, &bias);
    duckdb_v2_value_destroy(&narrow);
    REQUIRE(bias == 7, "bad integer cast");
    CALL(value_create_bigint, factory, (int64_t)INT32_MAX + 1, &wide);
    REQUIRE(duckdb_v2_value_cast(factory, wide, integer, &narrow, NULL), "integer overflow accepted");
    duckdb_v2_value_destroy(&wide);
    duckdb_v2_logical_type_destroy(&integer);
    CALL(copy_to_bind_get_option_name, info, 2, &name);
    REQUIRE(equal(name, "marker"), "bad COPY marker name");
    CALL(copy_to_bind_get_option_value, info, 2, &value);
    CALL(value_get_varchar, value, &text);
    bool valid = equal(text, "yes");
    duckdb_v2_value_destroy(&value);
    REQUIRE(valid, "rejected marker");
}

static void batch_size(duckdb_v2_copy_to_batch_size_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    CALL(copy_to_batch_size_set_target, info, 2301);
}

static void to_init(duckdb_v2_copy_to_init_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    duckdb_v2_str path;
    CALL(copy_to_init_get_file_path, info, &path);
    duckdb_v2_opaque temp = bind_path(path);
    duckdb_v2_opaque file = open_path(((binding *)temp.ptr)->path, "wb");
    release_bind(temp.ptr);
    REQUIRE(file.ptr, "writer open failed");
    CALL(copy_to_init_set_init_data, info, &file);
}

typedef struct {
    duckdb_v2_column_data_collection_handle rows;
    duckdb_v2_column_data_collection_shared_scan_state_handle shared;
    duckdb_v2_column_data_collection_worker_scan_state_handle worker;
    duckdb_v2_data_chunk_handle chunk;
} batch;

static void release_batch(void *p) {
    batch *b = p;
    duckdb_v2_data_chunk_destroy(&b->chunk);
    duckdb_v2_column_data_collection_worker_scan_state_destroy(&b->worker);
    duckdb_v2_column_data_collection_shared_scan_state_destroy(&b->shared);
    duckdb_v2_column_data_collection_destroy(&b->rows);
    release(p);
}

static void prepare(duckdb_v2_copy_to_batch_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    void *bound;
    CALL(copy_to_batch_get_bind_data, info, &bound);
    binding *schema = bound;
    batch *b = calloc(1, sizeof(*b));
    if (!b) abort();
    ++live;
    ++batches;
    duckdb_v2_opaque data = {.ptr = b, .destroy = release_batch};
    CALL(copy_to_batch_set_batch_data, info, &data);
    CALL(copy_to_batch_take_input, info, &b->rows);
    duckdb_v2_column_data_collection_handle again = NULL;
    REQUIRE(duckdb_v2_copy_to_batch_take_input(info, &again, NULL) && !again, "collection taken twice");
    duckdb_v2_factory_handle factory;
    CALL(context_get_factory, context, &factory);
    CALL(data_chunk_create, factory, &schema->type, 1, &b->chunk);
    CALL(column_data_collection_shared_scan_state_create, b->rows, &b->shared);
    CALL(column_data_collection_worker_scan_state_create, b->rows, &b->worker);
}

static void flush(duckdb_v2_copy_to_flush_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    void *file, *data;
    CALL(copy_to_flush_get_init_data, info, &file);
    CALL(copy_to_flush_get_batch_data, info, &data);
    batch *b = data;
    idx_t n, seen = 0;
    CALL(column_data_collection_row_count, b->rows, &n);
    for (;;) {
        bool found;
        CALL(column_data_collection_scan, b->rows, b->shared, b->worker, b->chunk, &found);
        if (!found) break;
        idx_t size;
        duckdb_v2_vector_handle v;
        CALL(data_chunk_get_size, b->chunk, &size);
        CALL(data_chunk_get_vector, b->chunk, 0, &v);
        for (idx_t row = 0; row < size; ++row) {
            duckdb_v2_value_handle value;
            bool missing;
            int64_t x = INT64_MIN;
            CALL(vector_get_value, v, row, &value);
            CALL(value_is_null, value, &missing);
            if (!missing) CALL(value_get_bigint, value, &x);
            duckdb_v2_value_destroy(&value);
            REQUIRE(x != -42, "rejected at flush");
            REQUIRE(fwrite(&x, sizeof(x), 1, file) == 1, "write failed");
        }
        seen += size;
    }
    REQUIRE(seen == n, "collection row count mismatch");
}

static void finish(duckdb_v2_copy_to_finalize_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    void *file;
    CALL(copy_to_finalize_get_init_data, info, &file);
    ++finishes;
    REQUIRE(!fflush(file), "flush failed");
}

static void from_bind(duckdb_v2_copy_from_bind_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    duckdb_v2_str path;
    CALL(copy_from_bind_get_file_path, info, &path);
    duckdb_v2_opaque data = bind_path(path);
    binding *b = data.ptr;
    CALL(copy_from_bind_set_bind_data, info, &data);
    idx_t n;
    CALL(copy_from_bind_get_column_count, info, &n);
    REQUIRE(n == 1, "expected one column");
    CALL(copy_from_bind_get_column_type, info, 0, &b->type);
    DUCKDB_V2_LOGICAL_TYPE_ID id;
    CALL(logical_type_get_id, b->type, &id);
    REQUIRE(id == DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, "expected BIGINT");
    CALL(copy_from_bind_set_cardinality, info, 2, false);
}

static void global(duckdb_v2_copy_from_init_global_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    void *bound;
    CALL(copy_from_init_global_get_bind_data, info, &bound);
    duckdb_v2_opaque file = open_path(((binding *)bound)->path, "rb");
    REQUIRE(file.ptr, "reader open failed");
    CALL(copy_from_init_global_set_global_state, info, &file);
    CALL(copy_from_init_global_set_max_threads, info, 1);
}

static void local(duckdb_v2_copy_from_init_local_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    void *file;
    CALL(copy_from_init_local_get_global_state, info, &file);
    duckdb_v2_opaque data = {.ptr = file};
    CALL(copy_from_init_local_set_local_state, info, &data);
}

static void read_rows(duckdb_v2_copy_from_exec_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    void *file, *same, *user;
    CALL(copy_from_exec_get_global_state, info, &file);
    CALL(copy_from_exec_get_local_state, info, &same);
    CALL(copy_from_exec_get_user_data, info, &user);
    REQUIRE(file == same && user == format, "wrong COPY reader state");
    duckdb_v2_data_chunk_handle chunk;
    duckdb_v2_vector_handle v;
    CALL(copy_from_exec_get_output_chunk, info, &chunk);
    CALL(data_chunk_get_vector, chunk, 0, &v);
    idx_t capacity;
    CALL(data_chunk_get_capacity, chunk, &capacity);
    if (capacity > 3001) capacity = 3001;
    int64_t rows[3001];
    idx_t n = fread(rows, sizeof(*rows), capacity, file);
    REQUIRE(!ferror(file), "read failed");
    CALL(vector_set_size, v, n);
    if (!n) return;
    void *data;
    CALL(vector_get_data_mutable, v, &data);
    memcpy(data, rows, n * sizeof(*rows));
    for (idx_t i = 0; i < n; ++i) {
        REQUIRE(rows[i] != -43, "rejected at read");
        if (rows[i] == INT64_MIN) CALL(vector_set_null, v, i);
    }
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, duckdb_v2_context_handle context, error_slot err) {
    duckdb_v2_factory_handle factory;
    CALL(context_get_factory, context, &factory);
    duckdb_v2_copy_function_handle fn;
    CALL(copy_function_create, factory, &fn);
    duckdb_v2_str name = {format, sizeof(format) - 1};
    duckdb_v2_opaque user = {.ptr = (void *)format, .destroy = close_format};
    CALL(copy_function_set_name, fn, &name);
    CALL(copy_function_set_file_extension, fn, &name);
    CALL(copy_function_set_user_data, fn, &user);
    CALL(copy_to_set_bind_callback, fn, to_bind);
    CALL(copy_to_set_init_callback, fn, to_init);
    CALL(copy_to_set_batch_size_callback, fn, batch_size);
    CALL(copy_to_set_batch_callback, fn, prepare);
    if (!getenv("ICEBLOOD_TEST_NO_FLUSH")) CALL(copy_to_set_flush_callback, fn, flush);
    CALL(copy_to_set_finalize_callback, fn, finish);
    CALL(copy_from_set_bind_callback, fn, from_bind);
    CALL(copy_from_set_init_global_callback, fn, global);
    CALL(copy_from_set_init_local_callback, fn, local);
    CALL(copy_from_set_exec_callback, fn, read_rows);
    duckdb_v2_extension_register_copy_function(extension, fn, err);
    duckdb_v2_copy_function_destroy(&fn);
}
