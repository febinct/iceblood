// Exercise both sequential and cursor-independent I/O in the same package.
#define DUCKDB_EXTENSION_NAME duck_files
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#include <duckdb_extension_v2.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

typedef duckdb_v2_error_info_handle *error_slot;
#define TEXT(s) (duckdb_v2_str){s, sizeof(s) - 1}
#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) goto cleanup; } while (0)
#define REQUIRE(expr) do { if (!(expr)) { fail(err, #expr); goto cleanup; } } while (0)
#define FLAG(name) CALL(file_open_options_set_flag, opts, DUCKDB_V2_FILE_FLAG_##name)

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

static void path_seen(const duckdb_v2_str *path, void *user, error_slot err) {
    const duckdb_v2_str *expected = user;
    if (!expected || path->len != expected->len || memcmp(path->ptr, expected->ptr, path->len))
        fail(err, "unexpected file path");
}

static void exercise(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle ctx, error_slot err) {
    duckdb_v2_file_open_options_handle opts = NULL;
    duckdb_v2_file_handle file = NULL;
    duckdb_v2_error_info_handle reason = NULL;
    duckdb_v2_value_handle input = NULL, output = NULL;
    duckdb_v2_vector_handle src, dst;
    duckdb_v2_factory_handle factory;
    duckdb_v2_file_system_handle fs;
    duckdb_v2_str path;
    idx_t n;
    bool exists;
    char data[8] = {0};
    CALL(context_get_factory, ctx, &factory);
    CALL(context_get_file_system, ctx, &fs);
    CALL(scalar_function_exec_get_arg, info, 0, &src);
    CALL(scalar_function_exec_get_result, info, &dst);
    CALL(vector_get_value, src, 0, &input);
    CALL(value_get_varchar, input, &path);
    CALL(file_system_path_expand, fs, &path, path_seen, &path);
    CALL(file_system_path_is_remote, fs, &TEXT("s3://bucket/key"), &exists);
    REQUIRE(exists);
    CALL(file_open_options_create, fs, &opts);
    FLAG(WRITE);
    FLAG(CREATE_NEW);
    FLAG(PARALLEL_ACCESS);
    CALL(file_system_open, fs, &path, opts, &file);
    duckdb_v2_file_open_options_destroy(&opts);
    CALL(file_write, file, "ab00e", 5, &n);
    REQUIRE(n == 5);
    CALL(file_write_at, file, "cd", 2, 2);
    CALL(file_tell, file, &n);
    REQUIRE(n == 5);
    CALL(file_sync, file);
    CALL(file_close, file);
    duckdb_v2_file_destroy(&file);
    REQUIRE(!opts && !file);
    CALL(file_system_path_exists, fs, &path, &exists);
    REQUIRE(exists);
    CALL(file_system_path_glob, fs, &path, path_seen, &path);
    REQUIRE(duckdb_v2_file_system_path_glob(fs, &path, path_seen, NULL, &reason) && reason);
    duckdb_v2_error_info_destroy(&reason);
    CALL(file_open_options_create, fs, &opts);
    FLAG(WRITE);
    FLAG(CREATE);
    FLAG(EXCLUSIVE_CREATE);
    REQUIRE(duckdb_v2_file_system_open(fs, &path, opts, &file, &reason) && reason && !file);
    duckdb_v2_error_info_destroy(&reason);
    duckdb_v2_file_open_options_destroy(&opts);
    CALL(file_open_options_create, fs, &opts);
    FLAG(WRITE);
    FLAG(APPEND);
    CALL(file_system_open, fs, &path, opts, &file);
    CALL(file_write, file, "f", 1, &n);
    REQUIRE(n == 1);
    duckdb_v2_file_destroy(&file);
    duckdb_v2_file_open_options_destroy(&opts);

    CALL(file_open_options_create, fs, &opts);
    FLAG(READ);
    FLAG(EXTERNAL_FILE_CACHE);
    CALL(file_open_options_set_value, opts, &TEXT("filename"), input);
    CALL(file_system_open, fs, &path, opts, &file);
    CALL(file_size, file, &n);
    REQUIRE(n == 6);
    CALL(file_read_at, file, data + 2, 4, 2);
    CALL(file_tell, file, &n);
    REQUIRE(n == 0);
    REQUIRE(duckdb_v2_file_read_at(file, data + 6, 1, 6, &reason) && reason);
    duckdb_v2_error_info_destroy(&reason);
    duckdb_v2_file_destroy(&file);
    // Reuse the options after the first file is gone.
    CALL(file_system_open, fs, &path, opts, &file);
    CALL(file_seek, file, 1);
    CALL(file_read, file, data + 1, 1, &n);
    REQUIRE(n == 1);
    CALL(file_read_at, file, data, 1, 0);
    CALL(file_seek, file, 6);
    CALL(file_read, file, data + 6, 2, &n);
    REQUIRE(n == 0);
    CALL(vector_set_size, dst, 1);
    CALL(value_create_varchar, factory, &(duckdb_v2_str){data, 6}, &output);
    CALL(vector_set_value, dst, 0, output);
cleanup:
    duckdb_v2_file_destroy(&file);
    duckdb_v2_file_open_options_destroy(&opts);
    duckdb_v2_error_info_destroy(&reason);
    duckdb_v2_value_destroy(&output);
    duckdb_v2_value_destroy(&input);
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle ext, duckdb_v2_context_handle ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    duckdb_v2_function_signature_handle sig;
    duckdb_v2_scalar_function_handle f = NULL;
    duckdb_v2_logical_type_handle str = NULL;
    CALL(context_get_factory, ctx, &factory);
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, NULL, NULL, 0, &str);
    CALL(scalar_function_create, factory, &f);
    CALL(scalar_function_set_name, f, &TEXT("duck_files"));
    CALL(scalar_function_get_signature, f, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("path"), str, NULL,
         DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(function_signature_set_return_type, sig, str);
    CALL(scalar_function_set_exec_callback, f, exercise);
    CALL(extension_register_scalar_function, ext, f);
cleanup:
    duckdb_v2_scalar_function_destroy(&f);
    duckdb_v2_logical_type_destroy(&str);
}
