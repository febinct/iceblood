// Compiled against DuckDB's public stable headers alone.
#define DUCKDB_EXTENSION_NAME legacy
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 1
#define DUCKDB_EXTENSION_API_VERSION_MINOR 5
#define DUCKDB_EXTENSION_API_VERSION_PATCH 6
#include <duckdb_extension.h>
#include <float.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

static int64_t delta = 2;
static duckdb_connection extra;

// A registered scalar may retain a connection until its extra info is destroyed.
static void close_connection(void *ptr) {
    duckdb_connection con = ptr;
    bool retained = con != NULL;
    duckdb_disconnect(&con);
    fprintf(stderr, "connection close: %d live\n", !retained || con != NULL);
}

static void mask(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    if (!duckdb_scalar_function_get_extra_info(info)) {
        duckdb_scalar_function_set_error(info, "missing retained connection");
        return;
    }
    duckdb_vector arg = duckdb_data_chunk_get_vector(input, 0);
    uint64_t *valid = duckdb_vector_get_validity(arg);
    duckdb_vector_ensure_validity_writable(output);
    uint64_t *result = duckdb_vector_get_validity(output);
    if (!result) {
        duckdb_scalar_function_set_error(info, "missing writable output mask");
        return;
    }
    int64_t *xs = duckdb_vector_get_data(arg), *ys = duckdb_vector_get_data(output);
    idx_t count = duckdb_data_chunk_get_size(input);
    for (idx_t i = 0; i < count; ++i) {
        if (valid && !duckdb_validity_row_is_valid(valid, i)) duckdb_validity_set_row_invalid(result, i);
        else ys[i] = valid ? xs[i] + 2 : xs[i] * 2;
    }
}

static void shift(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    int64_t *add = duckdb_scalar_function_get_extra_info(info);
    if (!add || duckdb_scalar_function_get_state(info) || duckdb_scalar_function_get_bind_data(info)) {
        duckdb_scalar_function_set_error(info, "missing scalar extra info");
        return;
    }
    duckdb_vector arg = duckdb_data_chunk_get_vector(input, 0);
    int64_t *xs = duckdb_vector_get_data(arg), *ys = duckdb_vector_get_data(output);
    uint64_t *valid = duckdb_vector_get_validity(arg);
    duckdb_vector_ensure_validity_writable(output);
    uint64_t *result = duckdb_vector_get_validity(output);
    idx_t count = duckdb_data_chunk_get_size(input);
    for (idx_t i = 0; i < count; ++i) {
        int64_t x = !valid || duckdb_validity_row_is_valid(valid, i) ? xs[i] : 40;
        if (x == -123) {
            duckdb_scalar_function_set_error(info, "scalar rejected -123");
            return;
        }
        duckdb_validity_set_row_validity(result, i, x != 3);
        ys[i] = x + *add;
    }
}

static void copy_bytes(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    duckdb_vector arg = duckdb_data_chunk_get_vector(input, 0);
    duckdb_string_t *xs = duckdb_vector_get_data(arg);
    uint64_t *valid = duckdb_vector_get_validity(arg);
    idx_t count = duckdb_data_chunk_get_size(input);
    for (idx_t i = 0; i < count; ++i) {
        if (valid && !duckdb_validity_row_is_valid(valid, i)) {
            duckdb_vector_ensure_validity_writable(output);
            duckdb_validity_set_row_invalid(duckdb_vector_get_validity(output), i);
        } else {
            duckdb_vector_assign_string_element_len(output, i, duckdb_string_t_data(&xs[i]),
                                                    duckdb_string_t_length(xs[i]));
        }
    }
}

static void constant(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    duckdb_logical_type type = duckdb_vector_get_column_type(duckdb_data_chunk_get_vector(input, 0));
    duckdb_vector scratch = duckdb_create_vector(type, 1);
    duckdb_destroy_logical_type(&type);
    duckdb_value val = duckdb_create_int64(42);
    duckdb_vector_reference_value(scratch, val);
    duckdb_destroy_value(&val);
    duckdb_vector_reference_vector(output, scratch);
    duckdb_destroy_vector(&scratch);
}

static void copy_vector(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    duckdb_vector_reference_vector(output, duckdb_data_chunk_get_vector(input, 0));
}

static bool scalar(duckdb_connection con, const char *name, duckdb_logical_type type, duckdb_scalar_function_t fn) {
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(f, name);
    duckdb_scalar_function_add_parameter(f, type);
    duckdb_scalar_function_set_return_type(f, type);
    duckdb_scalar_function_set_function(f, fn);
    if (fn == shift) {
        duckdb_scalar_function_set_extra_info(f, &delta, NULL);
        duckdb_scalar_function_set_extra_info(f, NULL, NULL);
        duckdb_scalar_function_set_special_handling(f);
    } else if (fn == mask) {
        duckdb_scalar_function_set_extra_info(f, extra, close_connection);
    }
    duckdb_state status = duckdb_register_scalar_function(con, f);
    duckdb_destroy_scalar_function(&f);
    return status == DuckDBSuccess;
}

static void bind_empty(duckdb_bind_info info) {
    duckdb_logical_type type = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_bind_add_result_column(info, "n", type);
    duckdb_destroy_logical_type(&type);
}

static void init_empty(duckdb_init_info info) {
    (void)info;
}

static void scan_empty(duckdb_function_info info, duckdb_data_chunk output) {
    (void)info;
    duckdb_data_chunk_set_size(output, 0);
}

static bool table(duckdb_connection con) {
    duckdb_table_function f = duckdb_create_table_function();
    duckdb_table_function_set_name(f, "legacy_empty");
    duckdb_table_function_set_bind(f, bind_empty);
    duckdb_table_function_set_init(f, init_empty);
    duckdb_table_function_set_function(f, scan_empty);
    duckdb_state status = duckdb_register_table_function(con, f);
    duckdb_destroy_table_function(&f);
    return status == DuckDBSuccess;
}

typedef struct {
    int64_t sum;
    bool seen;
    bool reject_merge;
} total;

static atomic_int live;

static void close_total(void *ptr) {
    fprintf(stderr, "legacy close: %d live\n", ptr == &live ? atomic_load(&live) : -1);
}

static idx_t state_size(duckdb_function_info info) {
    (void)info;
    return sizeof(total);
}

static void init(duckdb_function_info info, duckdb_aggregate_state state) {
    (void)info;
    *(total *)state = (total){0};
    ++live;
}

static void update(duckdb_function_info info, duckdb_data_chunk input, duckdb_aggregate_state *states) {
    if (duckdb_aggregate_function_get_extra_info(info) != &live) {
        duckdb_aggregate_function_set_error(info, "missing aggregate extra info");
        return;
    }
    duckdb_vector arg = duckdb_data_chunk_get_vector(input, 0);
    int64_t *xs = duckdb_vector_get_data(arg);
    uint64_t *valid = duckdb_vector_get_validity(arg);
    idx_t count = duckdb_data_chunk_get_size(input);
    for (idx_t i = 0; i < count; ++i) {
        if (valid && !duckdb_validity_row_is_valid(valid, i)) continue;
        if (xs[i] == -123) {
            duckdb_aggregate_function_set_error(info, "aggregate rejected -123");
            return;
        }
        total *t = (total *)states[i];
        t->sum += xs[i];
        t->seen = true;
        t->reject_merge |= xs[i] == -124;
    }
}

static void count_rows(duckdb_function_info info, duckdb_data_chunk input, duckdb_aggregate_state *states) {
    (void)info;
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(input); ++i) {
        total *t = (total *)states[i];
        t->seen = true;
        t->sum++;
    }
}

static void combine(duckdb_function_info info, duckdb_aggregate_state *source,
                    duckdb_aggregate_state *target, idx_t count) {
    for (idx_t i = 0; i < count; ++i) {
        total *from = (total *)source[i], *to = (total *)target[i];
        if (from->reject_merge) {
            duckdb_aggregate_function_set_error(info, "combine rejected -124");
            return;
        }
        to->sum += from->sum;
        to->seen |= from->seen;
    }
}

static void finalize(duckdb_function_info info, duckdb_aggregate_state *states, duckdb_vector result,
                     idx_t count, idx_t offset) {
    (void)info;
    int64_t *data = duckdb_vector_get_data(result);
    duckdb_vector_ensure_validity_writable(result);
    uint64_t *valid = duckdb_vector_get_validity(result);
    for (idx_t i = 0; i < count; ++i) {
        total *t = (total *)states[i];
        if (t->seen) data[offset + i] = t->sum;
        else duckdb_validity_set_row_invalid(valid, offset + i);
    }
}

static void destroy(duckdb_aggregate_state *states, idx_t count) {
    (void)states;
    live -= (int)count;
}

static bool aggregate(duckdb_connection con, duckdb_logical_type type, bool rows) {
    duckdb_aggregate_function f = duckdb_create_aggregate_function();
    duckdb_aggregate_function_set_name(f, rows ? "legacy_rows" : "legacy_total");
    duckdb_aggregate_function_add_parameter(f, type);
    duckdb_aggregate_function_set_return_type(f, type);
    if (!rows) duckdb_aggregate_function_set_extra_info(f, &live, close_total);
    duckdb_aggregate_function_set_extra_info(f, NULL, NULL);
    duckdb_aggregate_function_set_functions(f, state_size, init, rows ? count_rows : update, combine, finalize);
    duckdb_aggregate_function_set_destructor(f, destroy);
    duckdb_state status = duckdb_register_aggregate_function(con, f);
    duckdb_destroy_aggregate_function(&f);
    return status == DuckDBSuccess;
}

static bool check_values(void) {
    duckdb_logical_type decimal = duckdb_create_decimal_type(18, 4);
    duckdb_logical_type list = duckdb_create_list_type(decimal);
    duckdb_destroy_logical_type(&decimal);
    duckdb_logical_type child = duckdb_list_type_child_type(list);
    duckdb_destroy_logical_type(&list);
    bool ok = duckdb_get_type_id(child) == DUCKDB_TYPE_DECIMAL &&
              duckdb_decimal_width(child) == 18 && duckdb_decimal_scale(child) == 4;
    duckdb_destroy_logical_type(&child);

    duckdb_value value = duckdb_create_int32(42);
    ok &= duckdb_get_int64(value) == 42;
    duckdb_destroy_value(&value);
    value = duckdb_create_uint64(UINT64_MAX);
    char *number = duckdb_get_varchar(value);
    duckdb_destroy_value(&value);
    ok &= number && !strcmp(number, "18446744073709551615");
    duckdb_free(number);
    value = duckdb_create_null_value();
    ok &= duckdb_is_null_value(value);
    duckdb_destroy_value(&value);
    ok &= !duckdb_is_null_value(NULL);
    value = duckdb_create_varchar("42");
    ok &= duckdb_get_int64(value) == 42;
    duckdb_destroy_value(&value);
    value = duckdb_create_int32(128);
    ok &= duckdb_get_int8(value) == INT8_MIN;
    duckdb_destroy_value(&value);
    value = duckdb_create_double(0.1);
    number = duckdb_get_varchar(value);
    ok &= number && !strcmp(number, "0.1");
    duckdb_free(number);
    duckdb_destroy_value(&value);
    value = duckdb_create_double(0x1.fffffe0000001p127);
    ok &= duckdb_get_float(value) == FLT_MAX;
    duckdb_destroy_value(&value);
    value = duckdb_create_varchar("it's ok");
    char *sql = duckdb_value_to_string(value);
    ok &= sql && !strcmp(sql, "'it''s ok'");
    duckdb_free(sql);
    duckdb_destroy_value(&value);
    value = duckdb_create_varchar("A\\x00");
    duckdb_blob decoded = duckdb_get_blob(value);
    ok &= decoded.size == 2 && decoded.data && !memcmp(decoded.data, "A\0", 2);
    duckdb_free(decoded.data);
    duckdb_destroy_value(&value);
    const uint8_t bytes[] = {0xff, 0, 0x7f};
    value = duckdb_create_blob(bytes, sizeof(bytes));
    char *escaped = duckdb_get_varchar(value);
    ok &= escaped && !strcmp(escaped, "\\xFF\\x00\\x7F");
    duckdb_free(escaped);
    duckdb_blob blob = duckdb_get_blob(value);
    duckdb_destroy_value(&value);
    ok &= blob.size == sizeof(bytes) && blob.data && !memcmp(blob.data, bytes, sizeof(bytes));
    duckdb_free(blob.data);
    duckdb_time_struct fields = {12, 34, 56, 789012};
    ok &= duckdb_to_time(fields).micros == 45296789012LL;
    duckdb_error_data error = duckdb_create_error_data(DUCKDB_ERROR_INVALID, "test");
    ok &= duckdb_error_data_has_error(error) && !duckdb_error_data_has_error(NULL);
    ok &= duckdb_error_data_error_type(NULL) == DUCKDB_ERROR_INVALID_TYPE;
    duckdb_destroy_error_data(&error);
    duckdb_logical_type alias_type = duckdb_create_logical_type(DUCKDB_TYPE_INTEGER);
    duckdb_logical_type_set_alias(alias_type, "score");
    duckdb_vector vec = duckdb_create_vector(alias_type, 3);
    duckdb_destroy_logical_type(&alias_type);
    alias_type = duckdb_vector_get_column_type(vec);
    char *alias = duckdb_logical_type_get_alias(alias_type);
    ok &= alias && !strcmp(alias, "score");
    duckdb_free(alias);
    duckdb_destroy_logical_type(&alias_type);
    duckdb_destroy_vector(&vec);
    duckdb_logical_type binary = duckdb_create_logical_type(DUCKDB_TYPE_BLOB);
    duckdb_vector scratch = duckdb_create_vector(binary, 2);
    duckdb_destroy_logical_type(&binary);
    duckdb_vector_assign_string_element(scratch, 0, "\xff");
    duckdb_vector_assign_string_element_len(scratch, 1, "\xff", 1);
    uint64_t *valid = duckdb_vector_get_validity(scratch);
    ok &= valid && !duckdb_validity_row_is_valid(valid, 0) && duckdb_validity_row_is_valid(valid, 1);
    duckdb_destroy_vector(&scratch);
    return ok;
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    if (!check_values()) {
        access->set_error(info, "DuckDB type or value round trip failed");
        return false;
    }
    if (duckdb_connect(*access->get_database(info), &extra) == DuckDBError) {
        access->set_error(info, "cannot open extra connection");
        return false;
    }
    duckdb_logical_type bigint = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_logical_type list = duckdb_create_list_type(bigint);
    duckdb_logical_type array = duckdb_create_array_type(bigint, 2);
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type blob = duckdb_create_logical_type(DUCKDB_TYPE_BLOB);
    bool ok = scalar(con, "legacy_mask", bigint, mask) &&
              table(con) &&
              scalar(con, "legacy_constant", bigint, constant) &&
              scalar(con, "legacy_shift", bigint, shift) &&
              scalar(con, "legacy_list", list, copy_vector) &&
              scalar(con, "legacy_array", array, copy_vector) &&
              scalar(con, "legacy_text", text, copy_bytes) &&
              scalar(con, "legacy_blob", blob, copy_bytes) &&
              aggregate(con, bigint, false) && aggregate(con, bigint, true);
    duckdb_destroy_logical_type(&bigint);
    duckdb_destroy_logical_type(&list);
    duckdb_destroy_logical_type(&array);
    duckdb_destroy_logical_type(&text);
    duckdb_destroy_logical_type(&blob);
    if (!ok) access->set_error(info, "legacy registration failed");
    return ok;
}
