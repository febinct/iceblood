// Cross chunk and array boundaries twice, exercising both sides of ownership transfer.
#define DUCKDB_EXTENSION_NAME duck_arrow_v2
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 2
#define DUCKDB_EXTENSION_API_VERSION_MINOR 0
#define DUCKDB_EXTENSION_API_VERSION_PATCH 1
#include <duckdb_extension_v2.h>
#include "../../extensions/duckdb/v1/arrow.h"
#include <string.h>

DUCKDB_EXTENSION_EXTERN

typedef duckdb_v2_error_info_handle *error_slot;
typedef duckdb_v2_context_handle context_handle;
typedef duckdb_v2_data_chunk_handle chunk_handle;
typedef duckdb_v2_vector_handle vector;
typedef duckdb_v2_logical_type_handle type;

#define TEXT(s) (duckdb_v2_str){s, sizeof(s) - 1}
#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) goto done; } while (0)
#define REQUIRE(test) do { if (!(test)) { fail(err, "Arrow check failed: " #test); goto done; } } while (0)

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

static void roundtrip(duckdb_v2_scalar_function_exec_info_handle info, context_handle ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    type types[3] = {0};
    duckdb_v2_str names[] = {TEXT("n"), TEXT("label"), TEXT("enabled")};
    duckdb_v2_arrow_exporter_handle exporter = NULL;
    duckdb_v2_arrow_importer_handle importer = NULL;
    duckdb_v2_schema_handle resolved = NULL;
    duckdb_v2_value_handle word = NULL;
    struct ArrowSchema schema = {0};
    struct ArrowArray arrays[3] = {0};
    chunk_handle chunk = NULL, received[3] = {0};
    vector id, label, enabled, result;
    idx_t n;
    int64_t sum = 0;
    void *values;
    duckdb_v2_str long_text = TEXT("a long café label");

    CALL(context_get_factory, ctx, &factory);
    CALL(factory_create_type_from_text, factory, &TEXT("INTEGER"), &types[0]);
    CALL(factory_create_type_from_text, factory, &TEXT("VARCHAR"), &types[1]);
    CALL(factory_create_type_from_text, factory, &TEXT("BOOLEAN"), &types[2]);
    CALL(arrow_exporter_create, ctx, types, names, 3, 3, &exporter);
    CALL(data_chunk_create, factory, types, 1, &chunk);
    REQUIRE(duckdb_v2_arrow_exporter_append(exporter, &chunk, true, false, NULL) == DUCKDB_V2_ERROR_INPUT_INVALID);
    REQUIRE(chunk);
    duckdb_v2_data_chunk_destroy(&chunk);
    CALL(data_chunk_create, factory, types, 3, &chunk);
    for (int i = 0; i < 3; ++i) duckdb_v2_logical_type_destroy(&types[i]);
    CALL(arrow_exporter_get_schema, exporter, &schema);
    REQUIRE(schema.release && schema.n_children == 3 && !strcmp(schema.children[0]->format, "i") &&
            !strcmp(schema.children[1]->format, "u") && !strcmp(schema.children[2]->format, "b"));
    CALL(value_create_varchar, factory, &long_text, &word);
    for (int batch = 0; batch < 2; ++batch) {
        idx_t rows = batch ? 5 : 2;
        CALL(data_chunk_get_vector, chunk, 0, &id);
        CALL(data_chunk_get_vector, chunk, 1, &label);
        CALL(data_chunk_get_vector, chunk, 2, &enabled);
        CALL(vector_set_size, id, rows);
        CALL(vector_set_size, label, rows);
        CALL(vector_set_size, enabled, rows);
        CALL(vector_get_data_mutable, id, &values);
        for (idx_t i = 0; i < rows; ++i) ((int32_t *)values)[i] = 1 + 2 * batch + i;
        CALL(vector_get_data_mutable, enabled, &values);
        for (idx_t i = 0; i < rows; ++i) {
            ((bool *)values)[i] = i % 2 == 0;
            CALL(vector_set_value, label, i, word);
        }
        if (!batch) CALL(vector_set_null, label, 1);
        CALL(arrow_exporter_append, exporter, &chunk, batch != 0, false);
        if (!batch) {
            REQUIRE(chunk);
            CALL(arrow_exporter_next_array, exporter, &arrays[0]);
            REQUIRE(!arrays[0].release);
            CALL(data_chunk_clear, chunk);
        }
    }
    REQUIRE(!chunk);
    CALL(arrow_exporter_next_array, exporter, &arrays[0]);
    CALL(arrow_exporter_next_array, exporter, &arrays[1]);
    CALL(arrow_exporter_next_array, exporter, &arrays[2]);
    REQUIRE(arrays[0].release && arrays[0].length == 3 && arrays[1].length == 3 && !arrays[2].release);
    CALL(arrow_exporter_append, exporter, NULL, false, true);
    CALL(arrow_exporter_next_array, exporter, &arrays[2]);
    duckdb_v2_arrow_exporter_destroy(&exporter);
    REQUIRE(arrays[2].release && arrays[2].length == 1 && arrays[0].children[1]->null_count == 1);

    CALL(arrow_importer_create, ctx, &schema, 4, &importer);
    schema.release(&schema);
    CALL(arrow_importer_get_schema, importer, &resolved);
    --arrays[0].n_children;
    REQUIRE(duckdb_v2_arrow_importer_append(importer, &arrays[0], true, false, NULL) == DUCKDB_V2_ERROR_INPUT_INVALID);
    ++arrays[0].n_children;
    REQUIRE(arrays[0].release);
    CALL(arrow_importer_append, importer, &arrays[0], false, false);
    REQUIRE(duckdb_v2_arrow_importer_append(importer, &arrays[1], true, false, NULL) == DUCKDB_V2_ERROR_INPUT_INVALID);
    CALL(arrow_importer_next_chunk, importer, &received[0]);
    REQUIRE(!received[0] && arrays[0].release);
    arrays[0].release(&arrays[0]);
    CALL(arrow_importer_append, importer, &arrays[1], true, false);
    REQUIRE(!arrays[1].release);
    CALL(arrow_importer_next_chunk, importer, &received[0]);
    CALL(arrow_importer_next_chunk, importer, &received[1]);
    REQUIRE(received[0] && !received[1]);
    CALL(arrow_importer_append, importer, &arrays[2], true, false);
    CALL(arrow_importer_next_chunk, importer, &received[1]);
    REQUIRE(!received[1]);
    CALL(arrow_importer_append, importer, NULL, false, true);
    CALL(arrow_importer_next_chunk, importer, &received[1]);
    CALL(arrow_importer_next_chunk, importer, &received[2]);
    REQUIRE(received[1] && !received[2]);
    duckdb_v2_arrow_importer_destroy(&importer);
    CALL(schema_get_count, resolved, &n);
    duckdb_v2_identifier_t name;
    type borrowed;
    DUCKDB_V2_LOGICAL_TYPE_ID kind;
    CALL(schema_get_field, resolved, 1, &name, &borrowed);
    CALL(logical_type_get_id, borrowed, &kind);
    REQUIRE(n == 3 && name.len == 5 && !memcmp(name.ptr, "label", 5) && kind == DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR);

    for (int batch = 0; batch < 2; ++batch) {
        CALL(data_chunk_get_size, received[batch], &n);
        REQUIRE(n == (batch ? 3 : 4));
        duckdb_v2_vector_view numbers, flags;
        CALL(data_chunk_get_vector, received[batch], 0, &id);
        CALL(data_chunk_get_vector, received[batch], 1, &label);
        CALL(data_chunk_get_vector, received[batch], 2, &enabled);
        CALL(vector_get_view, id, &numbers);
        CALL(vector_get_view, enabled, &flags);
        duckdb_v2_value_destroy(&word);
        for (idx_t i = 0; i < n; ++i) {
            int32_t value = ((const int32_t *)numbers.data)[i];
            REQUIRE(value == (int32_t)(batch * 4 + i + 1));
            if (((const bool *)flags.data)[i]) sum += value;
            CALL(vector_get_value, label, i, &word);
            bool missing;
            CALL(value_is_null, word, &missing);
            REQUIRE(missing == (value == 2));
            if (!missing) {
                duckdb_v2_str text;
                CALL(value_get_varchar, word, &text);
                REQUIRE(text.len == long_text.len && !memcmp(text.ptr, long_text.ptr, text.len));
            }
            duckdb_v2_value_destroy(&word);
        }
    }
    CALL(scalar_function_exec_get_row_count, info, &n);
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(vector_set_size, result, n);
    CALL(vector_get_data_mutable, result, &values);
    for (idx_t i = 0; i < n; ++i) ((int64_t *)values)[i] = sum;
done:
    duckdb_v2_arrow_exporter_destroy(&exporter);
    duckdb_v2_arrow_importer_destroy(&importer);
    duckdb_v2_data_chunk_destroy(&chunk);
    duckdb_v2_schema_destroy(&resolved);
    duckdb_v2_value_destroy(&word);
    if (schema.release) schema.release(&schema);
    for (int i = 0; i < 3; ++i) {
        duckdb_v2_logical_type_destroy(&types[i]);
        duckdb_v2_data_chunk_destroy(&received[i]);
        if (arrays[i].release) arrays[i].release(&arrays[i]);
    }
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, context_handle ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    duckdb_v2_scalar_function_handle fn = NULL;
    duckdb_v2_function_signature_handle sig;
    type result = NULL;
    CALL(context_get_factory, ctx, &factory);
    CALL(factory_create_type_from_text, factory, &TEXT("BIGINT"), &result);
    CALL(scalar_function_create, factory, &fn);
    CALL(scalar_function_set_name, fn, &TEXT("v2_arrow_roundtrip"));
    CALL(scalar_function_get_signature, fn, &sig);
    CALL(function_signature_set_return_type, sig, result);
    CALL(scalar_function_set_exec_callback, fn, roundtrip);
    CALL(extension_register_scalar_function, extension, fn);
done:
    duckdb_v2_logical_type_destroy(&result);
    duckdb_v2_scalar_function_destroy(&fn);
}
