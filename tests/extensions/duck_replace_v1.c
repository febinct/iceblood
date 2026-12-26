// A replacement passes a string and an integer to a registered table.
// The same table callback reads a COPY target's predeclared schema.
#define DUCKDB_EXTENSION_NAME duck_replace_v1
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 1
#define DUCKDB_EXTENSION_API_VERSION_MINOR 5
#define DUCKDB_EXTENSION_API_VERSION_PATCH 6
#include <duckdb_extension.h>

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

static atomic_int live;
static int first = 1, second = 2;

static void *allocate(size_t n) {
    ++live;
    return calloc(1, n);
}

static void release(void *p) {
    --live;
    free(p);
}

static void end_hook(void *p) {
    fprintf(stderr, "v1 hook %d close: 0 live\n", *(int *)p);
}

static void end_format(void *p) {
    fprintf(stderr, "v1 format close: %d live\n", p == &live ? atomic_load(&live) : -1);
}

static void add(duckdb_replacement_scan_info info, duckdb_value v) {
    duckdb_replacement_scan_add_parameter(info, v);
    duckdb_destroy_value(&v);
}

static void replace(duckdb_replacement_scan_info info, const char *name, void *p) {
    int id = *(int *)p;
    if (!strcmp(name, "reject_scan")) {
        duckdb_replacement_scan_set_function_name(info, "probe_rows");
        duckdb_replacement_scan_set_error(info, "replacement rejected");
        return;
    }
    if (!strcmp(name, "unsafe_scan")) {
        duckdb_replacement_scan_set_function_name(info, "probe_rows(1); select 42 --");
        return;
    }
    if (!strcmp(name, "either_scan") || (id == 2 && strstr(name, ".probe"))) {
        add(info, duckdb_create_varchar(name));
        add(info, duckdb_create_int64(id));
        char fn[] = "probe_rows";
        duckdb_replacement_scan_set_function_name(info, fn);
        memset(fn, 0, sizeof(fn));
    } else if (id == 1) {
        // No function means decline. The next callback starts with no arguments.
        add(info, duckdb_create_int64(-1));
    }
}

typedef struct {
    int64_t n;
    char text[];
} row;

static void bind_reader(duckdb_bind_info info) {
    duckdb_value path = duckdb_bind_get_parameter(info, 0);
    char *text = duckdb_get_varchar(path);
    duckdb_destroy_value(&path);
    if (!text) {
        duckdb_bind_set_error(info, "missing path");
        return;
    }
    row *r = allocate(sizeof(*r) + strlen(text) + 1);
    strcpy(r->text, text);
    duckdb_free(text);
    duckdb_bind_set_bind_data(info, r, release);
    if (duckdb_table_function_bind_get_result_column_count(info)) {
        const char *name = duckdb_table_function_bind_get_result_column_name(info, 0);
        duckdb_logical_type type = duckdb_table_function_bind_get_result_column_type(info, 0);
        if (!name || strcmp(name, "total") || duckdb_get_type_id(type) != DUCKDB_TYPE_BIGINT)
            duckdb_bind_set_error(info, "wrong COPY target");
        duckdb_destroy_logical_type(&type);
        FILE *f = fopen(r->text, "r");
        if (!f || fscanf(f, "%" SCNd64, &r->n) != 1) duckdb_bind_set_error(info, "bad COPY input");
        if (f) fclose(f);
        duckdb_value option = duckdb_bind_get_named_parameter(info, "bias");
        if (option) r->n += duckdb_get_int32(option);
        duckdb_destroy_value(&option);
        return;
    }
    duckdb_value number = duckdb_bind_get_parameter(info, 1);
    r->n = duckdb_get_int64(number);
    duckdb_destroy_value(&number);
    duckdb_logical_type integer = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_logical_type str = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_bind_add_result_column(info, "n", integer);
    duckdb_bind_add_result_column(info, "label", str);
    duckdb_destroy_logical_type(&integer);
    duckdb_destroy_logical_type(&str);
}

static void init_reader(duckdb_init_info info) {
    duckdb_init_set_init_data(info, allocate(sizeof(bool)), release);
}

static void read_row(duckdb_function_info info, duckdb_data_chunk chunk) {
    bool *done = duckdb_function_get_init_data(info);
    row *r = duckdb_function_get_bind_data(info);
    if (*done) {
        duckdb_data_chunk_set_size(chunk, 0);
        return;
    }
    *done = true;
    *(int64_t *)duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 0)) = r->n;
    if (duckdb_data_chunk_get_column_count(chunk) == 2)
        duckdb_vector_assign_string_element(duckdb_data_chunk_get_vector(chunk, 1), 0, r->text);
    duckdb_data_chunk_set_size(chunk, 1);
}

static duckdb_table_function reader(bool copy) {
    duckdb_table_function f = duckdb_create_table_function();
    duckdb_table_function_set_name(f, copy ? "probe_input" : "probe_rows");
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type n = duckdb_create_logical_type(copy ? DUCKDB_TYPE_INTEGER : DUCKDB_TYPE_BIGINT);
    duckdb_table_function_add_parameter(f, text);
    if (copy) duckdb_table_function_add_named_parameter(f, "bias", n);
    else duckdb_table_function_add_parameter(f, n);
    duckdb_destroy_logical_type(&text);
    duckdb_destroy_logical_type(&n);
    duckdb_table_function_set_bind(f, bind_reader);
    duckdb_table_function_set_init(f, init_reader);
    duckdb_table_function_set_function(f, read_row);
    return f;
}

static void bind_writer(duckdb_copy_function_bind_info info) {
    int64_t *total = allocate(sizeof(*total));
    duckdb_copy_function_bind_set_bind_data(info, total, release);
    duckdb_logical_type type = duckdb_copy_function_bind_get_column_type(info, 0);
    if (duckdb_copy_function_bind_get_extra_info(info) != &live ||
        duckdb_copy_function_bind_get_column_count(info) != 1 || duckdb_get_type_id(type) != DUCKDB_TYPE_BIGINT)
        duckdb_copy_function_bind_set_error(info, "expected one BIGINT");
    duckdb_destroy_logical_type(&type);
    duckdb_value options = duckdb_copy_function_bind_get_options(info);
    if (!duckdb_is_null_value(options)) {
        char *name = duckdb_struct_type_child_name(duckdb_get_value_type(options), 0);
        if (!name || strcmp(name, "BIAS")) duckdb_copy_function_bind_set_error(info, "missing BIAS");
        duckdb_free(name);
        duckdb_value bias = duckdb_get_struct_child(options, 0);
        *total = duckdb_get_int32(bias);
        duckdb_destroy_value(&bias);
    }
    duckdb_destroy_value(&options);
}

static void init_writer(duckdb_copy_function_global_init_info info) {
    const char *path = duckdb_copy_function_global_init_get_file_path(info);
    char *copy = allocate(strlen(path) + 1);
    duckdb_copy_function_global_init_set_global_state(info, strcpy(copy, path), release);
    if (!duckdb_copy_function_global_init_get_bind_data(info) || strstr(path, "fail_init"))
        duckdb_copy_function_global_init_set_error(info, "failed to start writer");
}

static void sink(duckdb_copy_function_sink_info info, duckdb_data_chunk chunk) {
    int64_t *total = duckdb_copy_function_sink_get_bind_data(info);
    const char *path = duckdb_copy_function_sink_get_global_state(info);
    if (strstr(path, "fail_sink")) {
        duckdb_copy_function_sink_set_error(info, "failed to write rows");
        return;
    }
    int64_t *data = duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 0));
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(chunk); ++i) *total += data[i];
}

static void finish(duckdb_copy_function_finalize_info info) {
    const char *path = duckdb_copy_function_finalize_get_global_state(info);
    int64_t *total = duckdb_copy_function_finalize_get_bind_data(info);
    FILE *f = strstr(path, "fail_finish") ? NULL : fopen(path, "w");
    if (!f) duckdb_copy_function_finalize_set_error(info, "failed to finish writer");
    else {
        fprintf(f, "%" PRId64 "\n", *total);
        fclose(f);
    }
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    duckdb_database db = *access->get_database(info);
    duckdb_add_replacement_scan(db, replace, &first, end_hook);
    duckdb_add_replacement_scan(db, replace, &second, end_hook);
    duckdb_table_function table = reader(false);
    bool ok = duckdb_register_table_function(con, table) == DuckDBSuccess;
    duckdb_destroy_table_function(&table);
    duckdb_copy_function format = duckdb_create_copy_function();
    duckdb_copy_function_set_name(format, "probe");
    duckdb_copy_function_set_extra_info(format, &live, end_format);
    duckdb_copy_function_set_bind(format, bind_writer);
    duckdb_copy_function_set_global_init(format, init_writer);
    duckdb_copy_function_set_sink(format, sink);
    duckdb_copy_function_set_finalize(format, finish);
    table = reader(true);
    duckdb_copy_function_set_copy_from_function(format, table);
    duckdb_destroy_table_function(&table);
    ok = ok && duckdb_register_copy_function(con, format) == DuckDBSuccess;
    duckdb_destroy_copy_function(&format);
    return ok;
}
