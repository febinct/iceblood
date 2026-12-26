// Config writes, macro registration and batch boundaries through the v2 API.
#define DUCKDB_EXTENSION_NAME duck_config
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#include <duckdb_extension_v2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

typedef duckdb_v2_context_handle context;
typedef duckdb_v2_error_info_handle *error_slot;
typedef duckdb_v2_value_handle value;
typedef duckdb_v2_logical_type_handle type;
#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) return; } while (0)
#define TEXT(s) (duckdb_v2_str){s, sizeof(s) - 1}
#define GLOBAL DUCKDB_V2_SETTING_SCOPE_GLOBAL
#define SESSION DUCKDB_V2_SETTING_SCOPE_SESSION
#define DEFAULT_SCOPE DUCKDB_V2_SETTING_SCOPE_DEFAULT
#define ID(k) DUCKDB_V2_LOGICAL_TYPE_ID_##k

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

static int owner;
static void release(void *ptr) {
    fprintf(stderr, "duck_config close: %d live\n", ptr == &owner ? 0 : 1);
}

static void update(duckdb_v2_custom_option_update_info_handle info, context ctx, error_slot err) {
    void *user;
    bool reset;
    DUCKDB_V2_SETTING_SCOPE scope;
    CALL(custom_option_update_get_user_data, info, &user);
    CALL(custom_option_update_get_scope, info, &scope);
    CALL(custom_option_update_is_reset, info, &reset);
    if (reset || user != &owner || (scope != GLOBAL && scope != SESSION)) return fail(err, "bad update info");
    value v;
    int64_t n;
    CALL(custom_option_update_get_value, info, &v);
    CALL(value_get_bigint, v, &n);
    duckdb_v2_value_destroy(&v);
    if (n < 0) return fail(err, "negative option rejected");
    duckdb_v2_factory_handle factory;
    CALL(context_get_factory, ctx, &factory);
    CALL(value_create_bigint, factory, n + (scope == SESSION ? 1 : 2), &v);
    CALL(custom_option_update_set_value, info, v);
    duckdb_v2_value_destroy(&v);
}

static void argc_of(duckdb_v2_scalar_function_exec_info_handle info, context ctx, error_slot err) {
    idx_t fixed, variadic, named, kwargs, count;
    CALL(scalar_function_exec_get_arg_count, info, &fixed, &variadic, &named, &kwargs);
    if (fixed || named || kwargs) return fail(err, "wrong variadic argument counts");
    duckdb_v2_factory_handle factory;
    duckdb_v2_vector_handle out;
    value v;
    CALL(context_get_factory, ctx, &factory);
    CALL(value_create_bigint, factory, (int64_t)variadic, &v);
    CALL(scalar_function_exec_get_result, info, &out);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, out, count);
    for (idx_t i = 0; i < count; ++i) CALL(vector_set_value, out, i, v);
    duckdb_v2_value_destroy(&v);
}

static void configure(duckdb_v2_scalar_function_exec_info_handle info, context ctx, error_slot err) {
    duckdb_v2_config_handle cfg;
    CALL(context_get_config, ctx, &cfg);
    const duckdb_v2_str name = TEXT("duck_revision");
    duckdb_v2_option_handle opt;
    CALL(config_get_option_by_name, cfg, &name, &opt);
    duckdb_v2_str description;
    CALL(option_get_description, opt, &description);
    bool global;
    CALL(option_supports_scope, opt, GLOBAL, &global);
    DUCKDB_V2_SETTING_SCOPE scope;
    CALL(option_get_default_scope, opt, &scope);
    if (description.len != 8 || memcmp(description.ptr, "revision", 8) || !global || scope != SESSION)
        return fail(err, "bad option metadata");
    value v;
    CALL(option_get_default_value, opt, &v);
    duckdb_v2_option_destroy(&opt);
    int64_t n;
    CALL(value_get_bigint, v, &n);
    duckdb_v2_value_destroy(&v);
    if (n != 3) return fail(err, "lost option default");

    idx_t count;
    CALL(config_get_option_count, cfg, &count);
    bool found = false;
    for (idx_t i = 0; i < count; ++i) {
        CALL(config_get_option_by_index, cfg, i, &opt);
        duckdb_v2_identifier_t actual;
        CALL(option_get_name, opt, &actual);
        if (actual.len == name.len && !memcmp(name.ptr, actual.ptr, name.len)) found = true;
        duckdb_v2_option_destroy(&opt);
    }
    if (!found) return fail(err, "option missing from enumeration");
    CALL(config_set_option_text, cfg, &name, &TEXT("10"), DEFAULT_SCOPE);
    CALL(config_set_option_text, cfg, &name, &TEXT("42"), GLOBAL);
    duckdb_v2_error_info_handle rejected = NULL;
    if (!duckdb_v2_config_set_option_text(cfg, &name, &TEXT("-1"), SESSION, &rejected) || !rejected)
        return fail(err, "update rejection ignored");
    duckdb_v2_error_info_destroy(&rejected);
    CALL(config_get_option_value, cfg, &TEXT("DUCK_REVISION"), &v, &scope);
    if (scope != SESSION) return fail(err, "global replaced session");
    duckdb_v2_vector_handle out;
    CALL(scalar_function_exec_get_result, info, &out);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, out, count);
    for (idx_t i = 0; i < count; ++i) CALL(vector_set_value, out, i, v);
    duckdb_v2_value_destroy(&v);
}

typedef struct {
    int64_t base, batch;
    bool emitted;
} cursor;

static void bind(duckdb_v2_function_bind_info_handle args, duckdb_v2_table_function_bind_info_handle result,
                 context ctx, error_slot err) {
    value file;
    duckdb_v2_str path;
    CALL(function_bind_get_arg_value, args, 0, &file);
    CALL(value_get_varchar, file, &path);
    cursor *scan = calloc(1, sizeof(*scan));
    if (!scan) return fail(err, "cannot allocate scan");
    char suffix = path.len ? path.ptr[path.len - 1] : 0;
    scan->base = suffix == 'b' ? 10 : suffix == 'c' ? 20 : 0;
    duckdb_v2_value_destroy(&file);
    duckdb_v2_opaque data = {.ptr = scan, .destroy = free};
    CALL(function_bind_set_bind_data, args, &data);
    duckdb_v2_factory_handle factory;
    type number;
    CALL(context_get_factory, ctx, &factory);
    CALL(factory_create_type_from_id, factory, ID(BIGINT), NULL, NULL, 0, &number);
    CALL(table_function_bind_add_result_column, result, &TEXT("n"), number);
    duckdb_v2_logical_type_destroy(&number);
}

static void metadata(duckdb_v2_table_function_get_bind_info_info_handle info, context ctx, error_slot err) {
    void *ptr;
    CALL(table_function_get_bind_info_get_bind_data, info, &ptr);
    if (!ptr) return fail(err, "missing reader bind data");
    duckdb_v2_factory_handle factory;
    value id;
    CALL(context_get_factory, ctx, &factory);
    const cursor *scan = ptr;
    CALL(value_create_int, factory, scan->base == 20 ? 18 : 17, &id);
    CALL(table_function_get_bind_info_set_column_identifier, info, 0, NULL, 0, id);
    CALL(table_function_get_bind_info_set_option, info, &TEXT("reader"), id);
    duckdb_v2_value_destroy(&id);
}

static void claim(duckdb_v2_table_function_claim_batch_info_handle info, context ctx, error_slot err) {
    (void)ctx;
    void *ptr;
    CALL(table_function_claim_batch_get_bind_data, info, &ptr);
    cursor *scan = ptr;
    scan->emitted = false;
    if (++scan->batch <= 3) CALL(table_function_claim_batch_set_claimed, info, true);
}

static void execute(duckdb_v2_table_function_exec_info_handle info, context ctx, error_slot err) {
    void *ptr;
    CALL(table_function_exec_get_bind_data, info, &ptr);
    cursor *scan = ptr;
    if (!scan->batch || scan->batch > 3) return fail(err, "exec without claim");
    if (scan->emitted || scan->batch == 2) return;
    scan->emitted = true;
    duckdb_v2_factory_handle factory;
    duckdb_v2_data_chunk_handle output;
    duckdb_v2_vector_handle column;
    value v;
    CALL(context_get_factory, ctx, &factory);
    CALL(table_function_exec_get_output_chunk, info, &output);
    CALL(data_chunk_get_vector, output, 0, &column);
    CALL(vector_set_size, column, 1);
    CALL(value_create_bigint, factory, scan->base + scan->batch, &v);
    CALL(vector_set_value, column, 0, v);
    duckdb_v2_value_destroy(&v);
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, context ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    CALL(context_get_factory, ctx, &factory);
    duckdb_v2_custom_option_handle option;
    value v;
    CALL(custom_option_create, factory, &option);
    CALL(custom_option_set_name, option, &TEXT("duck_revision"));
    CALL(custom_option_set_description, option, &TEXT("revision"));
    CALL(value_create_bigint, factory, 3, &v);
    CALL(custom_option_set_default_value, option, v);
    duckdb_v2_value_destroy(&v);
    CALL(custom_option_set_default_scope, option, SESSION);
    duckdb_v2_opaque user = {.ptr = &owner, .destroy = release};
    CALL(custom_option_set_user_data, option, &user);
    CALL(custom_option_set_update_callback, option, update);
    CALL(extension_register_custom_option, extension, option);
    duckdb_v2_custom_option_destroy(&option);

    type number, path, any;
    CALL(factory_create_type_from_id, factory, ID(BIGINT), NULL, NULL, 0, &number);
    CALL(factory_create_type_from_id, factory, ID(VARCHAR), NULL, NULL, 0, &path);
    CALL(factory_create_type_from_id, factory, ID(ANY), NULL, NULL, 0, &any);
    duckdb_v2_function_signature_handle sig;
    duckdb_v2_scalar_function_handle scalar;
    CALL(scalar_function_create, factory, &scalar);
    CALL(scalar_function_set_name, scalar, &TEXT("duck_configure"));
    CALL(scalar_function_get_signature, scalar, &sig);
    CALL(function_signature_set_return_type, sig, number);
    CALL(scalar_function_set_property, scalar, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
         DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE);
    CALL(scalar_function_set_exec_callback, scalar, configure);
    CALL(extension_register_scalar_function, extension, scalar);
    duckdb_v2_scalar_function_destroy(&scalar);

    CALL(scalar_function_create, factory, &scalar);
    CALL(scalar_function_set_name, scalar, &TEXT("duck_argc_of"));
    CALL(scalar_function_get_signature, scalar, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("args"), any, NULL,
         DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_VARIADIC);
    CALL(function_signature_set_return_type, sig, number);
    CALL(scalar_function_set_exec_callback, scalar, argc_of);
    CALL(extension_register_scalar_function, extension, scalar);
    duckdb_v2_scalar_function_destroy(&scalar);

    duckdb_v2_table_function_handle table;
    CALL(table_function_create, factory, &table);
    CALL(table_function_set_name, table, &TEXT("duck_one_file"));
    CALL(table_function_get_signature, table, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("path"), path, NULL,
         DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(table_function_set_bind_callback, table, bind);
    CALL(table_function_set_exec_callback, table, execute);
    CALL(table_function_set_claim_batch_callback, table, claim);
    CALL(table_function_set_get_bind_info_callback, table, metadata);
    CALL(extension_register_table_function, extension, table);
    duckdb_v2_table_function_destroy(&table);

    duckdb_v2_multi_file_function_handle reader;
    CALL(multi_file_function_create, factory, &reader);
    CALL(multi_file_function_set_name, reader, &TEXT("duck_files"));
    CALL(multi_file_function_set_single_file_function, reader, &TEXT("duck_one_file"));
    CALL(extension_register_multi_file_function, extension, reader);
    duckdb_v2_multi_file_function_destroy(&reader);

    duckdb_v2_macro_function_handle macro;
    CALL(macro_function_create, factory, DUCKDB_V2_MACRO_FUNCTION_TYPE_SCALAR, &macro);
    CALL(macro_function_set_name, macro, &TEXT("duck_twice"));
    CALL(macro_function_get_signature, macro, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("x"), any, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
    CALL(macro_function_set_body, macro, &TEXT("x * 2"));
    CALL(extension_register_macro_function, extension, macro);
    duckdb_v2_macro_function_destroy(&macro);
    duckdb_v2_logical_type_destroy(&number);
    duckdb_v2_logical_type_destroy(&path);
    duckdb_v2_logical_type_destroy(&any);
}
