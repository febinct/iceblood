// Exercise the same scratch BLOB -> GEOMETRY vector cast as st_read_multi.
#define DUCKDB_EXTENSION_NAME geo_v2
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#include <duckdb_extension_v2.h>
#include <stdlib.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

typedef duckdb_v2_error_info_handle *error_slot;
typedef duckdb_v2_logical_type_handle type;
typedef duckdb_v2_vector_handle vector;
typedef duckdb_v2_value_handle value;
typedef duckdb_v2_scalar_function_exec_info_handle scalar_info;
typedef duckdb_v2_context_handle context_handle;
#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) return; } while (0)
#define TEXT(s) (duckdb_v2_str){s, sizeof(s) - 1}
#define ID(k) DUCKDB_V2_LOGICAL_TYPE_ID_##k

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

static void cast_wkb(scalar_info info, context_handle ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    vector src, dst;
    void *user;
    CALL(context_get_factory, ctx, &factory);
    CALL(scalar_function_exec_get_arg, info, 0, &src);
    CALL(scalar_function_exec_get_result, info, &dst);
    CALL(scalar_function_exec_get_user_data, info, &user);
    bool converted;
    duckdb_v2_error_info_handle reason = NULL;
    DUCKDB_V2_CAST_MODE mode = user ? DUCKDB_V2_CAST_MODE_TRY : DUCKDB_V2_CAST_MODE_NORMAL;
    CALL(vector_cast, factory, src, dst, mode, &converted, &reason);
    if (converted == (reason != NULL)) return fail(err, "wrong TRY_CAST status");
    duckdb_v2_error_info_destroy(&reason);
}

static void echo(scalar_info info, context_handle ctx, error_slot err) {
    (void)ctx;
    vector src, dst;
    idx_t count;
    CALL(scalar_function_exec_get_arg, info, 0, &src);
    CALL(scalar_function_exec_get_result, info, &dst);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, dst, count);
    for (idx_t i = 0; i < count; ++i) {
        value cell;
        CALL(vector_get_value, src, i, &cell);
        CALL(vector_set_value, dst, i, cell);
        duckdb_v2_value_destroy(&cell);
    }
}

static void typename_of(scalar_info info, context_handle ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    vector src, dst;
    idx_t count;
    type actual;
    duckdb_v2_identifier_t name;
    CALL(context_get_factory, ctx, &factory);
    CALL(scalar_function_exec_get_arg, info, 0, &src);
    CALL(scalar_function_exec_get_result, info, &dst);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, dst, count);
    CALL(vector_get_logical_type, src, &actual);
    CALL(logical_type_get_name, actual, &name);
    value cell;
    CALL(value_create_varchar, factory, &name, &cell);
    duckdb_v2_logical_type_destroy(&actual);
    for (idx_t i = 0; i < count; ++i) CALL(vector_set_value, dst, i, cell);
    duckdb_v2_value_destroy(&cell);
}

typedef struct { bool done; value blob; } cursor;

static void release(void *ptr) {
    cursor *c = ptr;
    duckdb_v2_value_destroy(&c->blob);
    free(c);
}

static void bind(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
                 context_handle ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    CALL(context_get_factory, ctx, &factory);
    cursor *c = calloc(1, sizeof(*c));
    if (!c) return fail(err, "out of memory");
    duckdb_v2_opaque data = {.ptr = c, .destroy = release};
    CALL(function_bind_set_bind_data, info, &data);
    CALL(function_bind_get_arg_value, info, 0, &c->blob);
    type arg, actual, geo, parsed;
    bool same;
    CALL(function_bind_get_arg_type, info, 0, &arg);
    CALL(value_get_logical_type, c->blob, &actual);
    CALL(logical_type_is_equal, arg, actual, &same);
    duckdb_v2_logical_type_destroy(&actual);
    duckdb_v2_logical_type_destroy(&arg);
    if (!same) return fail(err, "ANY lost the bound type");
    value crs;
    CALL(value_create_varchar, factory, &TEXT("OGC:CRS84"), &crs);
    CALL(factory_create_type_from_id, factory, ID(GEOMETRY), NULL, &crs, 1, &geo);
    duckdb_v2_value_destroy(&crs);
    CALL(factory_create_type_from_text, factory, &TEXT("GEOMETRY('OGC:CRS84')"), &parsed);
    CALL(logical_type_is_equal, geo, parsed, &same);
    duckdb_v2_logical_type_destroy(&parsed);
    if (!same) return fail(err, "GEOMETRY parameters differ");
    CALL(table_function_bind_add_result_column, result, &TEXT("shape"), geo);
    duckdb_v2_logical_type_destroy(&geo);
}

static void scan(duckdb_v2_table_function_exec_info_handle info, context_handle ctx, error_slot err) {
    void *ptr;
    CALL(table_function_exec_get_bind_data, info, &ptr);
    cursor *c = ptr;
    if (c->done) return;
    c->done = true;
    duckdb_v2_factory_handle factory;
    duckdb_v2_data_chunk_handle output, scratch;
    vector src, dst;
    type blob, geo;
    CALL(context_get_factory, ctx, &factory);
    CALL(table_function_exec_get_output_chunk, info, &output);
    CALL(data_chunk_get_vector, output, 0, &dst);
    CALL(vector_get_logical_type, dst, &geo);
    idx_t count;
    duckdb_v2_identifier_t name;
    duckdb_v2_str text;
    value crs;
    CALL(logical_type_get_param_count, geo, &count);
    CALL(logical_type_get_param, geo, 0, &name, &crs);
    CALL(value_get_varchar, crs, &text);
    if (count != 1 || name.len || text.len != 9 || memcmp(text.ptr, "OGC:CRS84", 9))
        return fail(err, "lost CRS parameter");
    duckdb_v2_value_destroy(&crs);
    duckdb_v2_logical_type_destroy(&geo);
    CALL(factory_create_type_from_id, factory, ID(BLOB), NULL, NULL, 0, &blob);
    CALL(data_chunk_create, factory, &blob, 1, &scratch);
    duckdb_v2_logical_type_destroy(&blob);
    CALL(data_chunk_get_vector, scratch, 0, &src);
    CALL(vector_set_size, src, 2);
    CALL(vector_set_value, src, 0, c->blob);
    CALL(vector_set_null, src, 1);
    CALL(vector_cast, factory, src, dst, DUCKDB_V2_CAST_MODE_NORMAL, NULL, NULL);
    duckdb_v2_data_chunk_destroy(&scratch);
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, context_handle ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    CALL(context_get_factory, ctx, &factory);
    type geo, blob, list, any, str, json, opaque;
    CALL(factory_create_type_from_id, factory, ID(BLOB), NULL, NULL, 0, &blob);
    CALL(factory_create_type_from_id, factory, ID(ANY), NULL, NULL, 0, &any);
    CALL(factory_create_type_from_id, factory, ID(VARCHAR), NULL, NULL, 0, &str);
    CALL(factory_create_type_from_text, factory, &TEXT("GEOMETRY"), &geo);
    CALL(factory_create_type_from_text, factory, &TEXT("GEOMETRY[]"), &list);
    CALL(factory_create_type_with_alias, factory, str, &TEXT("JSON"), &json);
    CALL(factory_create_type_with_alias, factory, blob, &TEXT("opaque_point"), &opaque);
    duckdb_v2_custom_type_handle custom;
    CALL(custom_type_create, factory, &custom);
    CALL(custom_type_set_name, custom, &TEXT("opaque_point"));
    CALL(custom_type_set_base_type, custom, blob);
    CALL(extension_register_custom_type, extension, custom);
    duckdb_v2_custom_type_destroy(&custom);
    struct {
        duckdb_v2_identifier_t name;
        type arg, result;
        duckdb_v2_scalar_function_exec_callback_fn callback;
    } functions[] = {
        {TEXT("duck_wkb"), blob, geo, cast_wkb},
        {TEXT("duck_try_wkb"), blob, geo, cast_wkb},
        {TEXT("duck_geo_list"), list, list, echo},
        {TEXT("duck_geo_json"), json, json, echo},
        {TEXT("duck_geo_kind"), any, str, typename_of},
        {TEXT("duck_opaque_kind"), opaque, str, typename_of},
    };
    static int try_cast;
    duckdb_v2_function_signature_handle sig;
    for (size_t i = 0; i < sizeof functions / sizeof *functions; ++i) {
        duckdb_v2_scalar_function_handle f;
        CALL(scalar_function_create, factory, &f);
        CALL(scalar_function_set_name, f, &functions[i].name);
        CALL(scalar_function_get_signature, f, &sig);
        CALL(function_signature_add_parameter, sig, &TEXT("x"), functions[i].arg, NULL,
             DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
        CALL(function_signature_set_return_type, sig, functions[i].result);
        if (i == 1) {
            duckdb_v2_opaque user = {.ptr = &try_cast};
            CALL(scalar_function_set_user_data, f, &user);
        }
        CALL(scalar_function_set_property, f, DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING,
             DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL);
        CALL(scalar_function_set_exec_callback, f, functions[i].callback);
        CALL(extension_register_scalar_function, extension, f);
        duckdb_v2_scalar_function_destroy(&f);
    }
    duckdb_v2_table_function_handle table;
    CALL(table_function_create, factory, &table);
    CALL(table_function_set_name, table, &TEXT("duck_geo_table"));
    CALL(table_function_get_signature, table, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("wkb"), any, NULL,
         DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(table_function_set_bind_callback, table, bind);
    CALL(table_function_set_exec_callback, table, scan);
    CALL(extension_register_table_function, extension, table);
    duckdb_v2_table_function_destroy(&table);
    duckdb_v2_logical_type_destroy(&geo);
    duckdb_v2_logical_type_destroy(&list);
    duckdb_v2_logical_type_destroy(&blob);
    duckdb_v2_logical_type_destroy(&any);
    duckdb_v2_logical_type_destroy(&str);
    duckdb_v2_logical_type_destroy(&json);
    duckdb_v2_logical_type_destroy(&opaque);
}
