// Probe for optional metadata, then keep the input open across bind and scan.
#define DUCKDB_EXTENSION_NAME duck_files_v1
#include <duckdb_extension.h>
#include <stdio.h>

DUCKDB_EXTENSION_EXTERN

#define REQUIRE(expr) do { if (!(expr)) { duckdb_bind_set_error(info, #expr); goto cleanup; } } while (0)

// The registration can hold resources from the description bind through
// the execution bind. Both scan payloads have gone when extra_info drops.
typedef struct {
    duckdb_client_context ctx;
    duckdb_file_system fs;
    duckdb_file_handle file;
    bool rebound;
} retained;

static void unload(void *ptr) {
    retained *r = ptr;
    bool ok = r->rebound && duckdb_file_handle_size(r->file) == 6;
    duckdb_destroy_client_context(&r->ctx);
    duckdb_destroy_file_system(&r->fs);
    duckdb_destroy_file_handle(&r->file);
    if (ok && !r->ctx && !r->fs && !r->file) fprintf(stderr, "v1 retained close: 0 live\n");
    duckdb_free(r);
}

static bool keep_file(duckdb_bind_info info, const char *path, duckdb_file_open_options opts) {
    retained *r = duckdb_bind_get_extra_info(info);
    if (!r) return true;
    if (!r->ctx) {
        duckdb_table_function_get_client_context(info, &r->ctx);
        r->fs = duckdb_client_context_get_file_system(r->ctx);
        return duckdb_file_system_open(r->fs, path, opts, &r->file) == DuckDBSuccess &&
               duckdb_file_handle_seek(r->file, 3) == DuckDBSuccess;
    }
    duckdb_file_system probe = duckdb_client_context_get_file_system(r->ctx);
    duckdb_file_handle other = NULL;
    r->rebound = probe && duckdb_file_system_open(r->fs, path, opts, &other) == DuckDBSuccess &&
                 duckdb_file_handle_size(other) == 6 && duckdb_file_handle_tell(r->file) == 3;
    duckdb_destroy_file_handle(&other);
    duckdb_destroy_file_system(&probe);
    return r->rebound;
}

static void release(void *ptr) {
    duckdb_file_handle file = ptr;
    duckdb_destroy_file_handle(&file);
}

static void bind_file(duckdb_bind_info info) {
    duckdb_client_context ctx = NULL;
    duckdb_table_function_get_client_context(info, &ctx);
    duckdb_file_system fs = duckdb_client_context_get_file_system(ctx);
    duckdb_destroy_client_context(&ctx);
    duckdb_file_open_options opts = duckdb_create_file_open_options();
    duckdb_value arg = duckdb_bind_get_parameter(info, 0);
    char *path = duckdb_get_varchar(arg);
    duckdb_destroy_value(&arg);
    arg = duckdb_bind_get_parameter(info, 1);
    char *missing = duckdb_get_varchar(arg);
    duckdb_destroy_value(&arg);
    duckdb_file_handle file = NULL, other = NULL;
    duckdb_error_data reason = NULL, status = NULL;
    REQUIRE(fs && !ctx && opts && path && missing);
    REQUIRE(duckdb_file_open_options_set_flag(opts, DUCKDB_FILE_FLAG_READ, true) == DuckDBSuccess);
    REQUIRE(duckdb_file_system_open(fs, missing, opts, &file) == DuckDBError && !file);
    reason = duckdb_file_system_error_data(fs);
    REQUIRE(duckdb_error_data_has_error(reason));
    if (duckdb_file_system_open(fs, path, opts, &file) != DuckDBSuccess) {
        status = duckdb_file_system_error_data(fs);
        duckdb_bind_set_error(info, duckdb_error_data_message(status));
        goto cleanup;
    }
    REQUIRE(duckdb_file_system_open(fs, path, opts, &other) == DuckDBSuccess);
    REQUIRE(keep_file(info, path, opts));
    duckdb_destroy_file_open_options(&opts);
    duckdb_destroy_file_system(&fs);
    REQUIRE(!fs && !opts && duckdb_error_data_message(reason)[0]);
    status = duckdb_file_handle_error_data(file);
    REQUIRE(status && !duckdb_error_data_has_error(status));
    REQUIRE(duckdb_file_handle_seek(other, 2) == DuckDBSuccess && duckdb_file_handle_tell(file) == 0);
    REQUIRE(duckdb_file_handle_close(other) == DuckDBSuccess);
    duckdb_destroy_file_handle(&other);
    REQUIRE(!other && duckdb_file_handle_size(file) == 6);
    REQUIRE(duckdb_file_handle_seek(file, -1) == DuckDBError);
    REQUIRE(duckdb_file_handle_seek(file, 1) == DuckDBSuccess);
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_bind_add_result_column(info, "payload", text);
    duckdb_destroy_logical_type(&text);
    duckdb_bind_set_bind_data(info, file, release);
    file = NULL;

cleanup:
    duckdb_destroy_file_handle(&file);
    duckdb_destroy_file_handle(&other);
    duckdb_destroy_file_open_options(&opts);
    duckdb_destroy_file_system(&fs);
    duckdb_destroy_error_data(&reason);
    duckdb_destroy_error_data(&status);
    duckdb_free(path);
    duckdb_free(missing);
}

static void init_file(duckdb_init_info info) {
    bool *done = duckdb_malloc(sizeof(*done));
    *done = false;
    duckdb_init_set_init_data(info, done, duckdb_free);
}

static void scan_file(duckdb_function_info info, duckdb_data_chunk out) {
    bool *done = duckdb_function_get_init_data(info);
    if (*done) {
        duckdb_data_chunk_set_size(out, 0);
        return;
    }
    *done = true;
    duckdb_file_handle file = duckdb_function_get_bind_data(info);
    char buf[8];
    if (duckdb_file_handle_tell(file) != 1 || duckdb_file_handle_read(file, buf, sizeof(buf)) != 5 ||
        duckdb_file_handle_tell(file) != 6 || duckdb_file_handle_read(file, buf, 1) != 0) {
        duckdb_function_set_error(info, "file cursor, short read or EOF");
        return;
    }
    duckdb_vector_assign_string_element_len(duckdb_data_chunk_get_vector(out, 0), 0, buf, 5);
    duckdb_data_chunk_set_size(out, 1);
}

static bool register_reader(duckdb_connection con, bool keep) {
    duckdb_table_function fn = duckdb_create_table_function();
    duckdb_table_function_set_name(fn, keep ? "retained_file" : "stable_file");
    if (keep) {
        retained *r = duckdb_malloc(sizeof(*r));
        *r = (retained){0};
        duckdb_table_function_set_extra_info(fn, r, unload);
    }
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_table_function_add_parameter(fn, text);
    duckdb_table_function_add_parameter(fn, text);
    duckdb_destroy_logical_type(&text);
    duckdb_table_function_set_bind(fn, bind_file);
    duckdb_table_function_set_init(fn, init_file);
    duckdb_table_function_set_function(fn, scan_file);
    bool ok = duckdb_register_table_function(con, fn) == DuckDBSuccess;
    duckdb_destroy_table_function(&fn);
    return ok;
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    bool ok = register_reader(con, false) && register_reader(con, true);
    if (!ok) access->set_error(info, "file reader registration failed");
    return ok;
}
