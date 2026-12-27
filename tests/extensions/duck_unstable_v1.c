// Exercise the last slot of each unstable table through its original offset.
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE v1.5.6
#include <duckdb_extension.h>
#include <string.h>

DUCKDB_EXTENSION_GLOBAL

static void echo(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    duckdb_vector src = duckdb_data_chunk_get_vector(input, 0);
    idx_t n = duckdb_data_chunk_get_size(input);
    duckdb_string_t *values = duckdb_vector_get_data(src);
    if (duckdb_unsafe_vector_assign_string_element_len) {
        for (idx_t i = 0; i < n; ++i)
            duckdb_unsafe_vector_assign_string_element_len(output, i, duckdb_string_t_data(&values[i]),
                                                          duckdb_string_t_length(values[i]));
        return;
    }
    duckdb_selection_vector sel = duckdb_create_selection_vector(n);
    if (!sel) return;
    sel_t *rows = duckdb_selection_vector_get_data_ptr(sel);
    for (idx_t i = 0; i < n; ++i) rows[i] = i;
    if (duckdb_vector_copy_sel) {
        duckdb_vector_copy_sel(src, output, sel, n, 0, 0);
    } else {
        for (idx_t i = 0; i < n; ++i)
            duckdb_vector_assign_string_element_len(output, i, duckdb_string_t_data(&values[rows[i]]),
                                                   duckdb_string_t_length(values[rows[i]]));
    }
    duckdb_destroy_selection_vector(sel);
}

static bool init(duckdb_extension_info info, struct duckdb_extension_access *access, const char *version,
                 size_t slots) {
    const void *api = access->get_api(info, version);
    if (!api) return false;
    const size_t width = sizeof(void (*)(void));
    if (slots == 546) {
        memcpy(&duckdb_ext_api, api, slots * width);
    } else {
        // Use only the common prefix and the trailing selection functions.
        size_t first = slots == 428 ? 425 : 455;
        memcpy(&duckdb_ext_api, api, 408 * width);
        memcpy((char *)&duckdb_ext_api + 541 * width, (const char *)api + first * width, (slots - first) * width);
    }
    duckdb_connection con;
    if (duckdb_connect(*access->get_database(info), &con) != DuckDBSuccess) return false;
    duckdb_scalar_function fn = duckdb_create_scalar_function();
    duckdb_logical_type type = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_scalar_function_set_name(fn, "unstable_echo");
    duckdb_scalar_function_add_parameter(fn, type);
    duckdb_scalar_function_set_return_type(fn, type);
    duckdb_scalar_function_set_function(fn, echo);
    duckdb_destroy_logical_type(&type);
    duckdb_state state = duckdb_register_scalar_function(con, fn);
    duckdb_destroy_scalar_function(&fn);
    duckdb_disconnect(&con);
    return state == DuckDBSuccess;
}

#define ENTRY(name, request, count) \
    DUCKDB_CAPI_ENTRY_VISIBILITY bool name##_init_c_api(duckdb_extension_info info, \
                                                       struct duckdb_extension_access *access) { \
        return init(info, access, request, count); \
    }

ENTRY(legacy130, "v1.3.0", 428)
ENTRY(legacy130_min, "v1.2.0", 428)
ENTRY(legacy144, "v1.4.4", 459)
ENTRY(legacy144_min, "v1.2.0", 459)
ENTRY(legacy152, "v1.5.2", 546)
ENTRY(legacy153, "v1.5.3", 546)
ENTRY(legacy154, "v1.5.4", 546)
ENTRY(legacy154_min, "v1.0.0", 546)
ENTRY(legacy155, "v1.5.5", 546)
ENTRY(legacy156, "v1.5.6", 546)
ENTRY(legacy_null, NULL, 546)
