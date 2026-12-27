// Scalar and table functions compiled against the public stable C API.
#define DUCKDB_EXTENSION_NAME duck_table_v1
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 1
#define DUCKDB_EXTENSION_API_VERSION_MINOR 5
#define DUCKDB_EXTENSION_API_VERSION_PATCH 6
#include <duckdb_extension.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

DUCKDB_EXTENSION_EXTERN

typedef struct {
    int64_t rows;
    int32_t bias;
} binding;

typedef struct {
    idx_t count, columns[2];
    binding *bound;
} projection;

static atomic_int live, starts, drift;

static void *allocate(size_t size) {
    ++live;
    return calloc(1, size);
}

static void release(void *p) {
    --live;
    free(p);
}

static void finish(void *p) {
    fprintf(stderr, "v1 table close: %d live, %d starts\n", p == &live ? atomic_load(&live) : -1,
            atomic_load(&starts));
}

static void finish_array(void *p) {
    fprintf(stderr, "v1 array close: %d live\n", p != &live);
}

static void add_payload(duckdb_bind_info info, bool widen) {
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type fields[] = {duckdb_create_logical_type(widen ? DUCKDB_TYPE_BIGINT : DUCKDB_TYPE_INTEGER),
                                    duckdb_create_list_type(text)};
    const char *names[] = {"score", "words"};
    duckdb_logical_type payload = duckdb_create_struct_type(fields, names, 2);
    duckdb_bind_add_result_column(info, "payload", payload);
    duckdb_destroy_logical_type(&payload);
    duckdb_destroy_logical_type(&fields[1]);
    duckdb_destroy_logical_type(&fields[0]);
    duckdb_destroy_logical_type(&text);
}

static void bind_rows(duckdb_bind_info info) {
    if (duckdb_bind_get_extra_info(info) != &live || duckdb_bind_get_parameter_count(info) != 1) {
        duckdb_bind_set_error(info, "bad bind arguments");
        return;
    }
    binding *b = allocate(sizeof(*b));
    duckdb_bind_set_bind_data(info, b, release);
    duckdb_value n = duckdb_bind_get_parameter(info, 0);
    b->rows = duckdb_is_null_value(n) ? 0 : duckdb_get_int64(n);
    duckdb_destroy_value(&n);
    if (b->rows == -1) {
        duckdb_bind_set_error(info, "rejected in bind");
        return;
    }
    duckdb_value pair = duckdb_bind_get_named_parameter(info, "pair");
    if (pair) {
        duckdb_logical_type type = duckdb_get_value_type(pair);
        if (duckdb_get_type_id(type) != DUCKDB_TYPE_ARRAY || duckdb_array_type_array_size(type) != 2)
            duckdb_bind_set_error(info, "wrong array type");
        duckdb_destroy_value(&pair);
    }
    duckdb_value heading = duckdb_bind_get_named_parameter(info, "heading");
    char *name = heading && !duckdb_is_null_value(heading) ? duckdb_get_varchar(heading) : NULL;
    duckdb_logical_type id = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_bind_add_result_column(info, name ? name : heading ? "missing" : "seq", id);
    duckdb_destroy_logical_type(&id);
    duckdb_free(name);
    duckdb_destroy_value(&heading);

    // Supplying offsets adds a column, even for a typed NULL.
    duckdb_value offsets = duckdb_bind_get_named_parameter(info, "offsets");
    if (offsets) {
        if (duckdb_is_null_value(offsets)) b->bias = -7;
        else {
            for (idx_t i = 0; i < duckdb_get_list_size(offsets); ++i) {
                duckdb_value item = duckdb_get_list_child(offsets, i);
                b->bias += duckdb_is_null_value(item) ? 10 : duckdb_get_int64(item);
                duckdb_destroy_value(&item);
            }
        }
        duckdb_destroy_value(&offsets);
        // Deliberately change only a nested leaf on rebind.
        add_payload(info, b->rows == -5 && ++drift > 1);
    }
    if (b->rows >= 0) duckdb_bind_set_cardinality(info, b->rows, true);
}

static void init_rows(duckdb_init_info info) {
    projection *p = allocate(sizeof(*p));
    ++starts;
    duckdb_init_set_init_data(info, p, release);
    duckdb_init_set_max_threads(info, 1);
    p->bound = duckdb_init_get_bind_data(info);
    p->count = duckdb_init_get_column_count(info);
    if (!p->bound || duckdb_init_get_extra_info(info) != &live || !p->count || p->count > 2) {
        duckdb_init_set_error(info, "bad init arguments");
        return;
    }
    for (idx_t i = 0; i < p->count; ++i) p->columns[i] = duckdb_init_get_column_index(info, i);
    if (p->bound->rows == -2) duckdb_init_set_error(info, "rejected in init");
}

static void local_rows(duckdb_init_info info) {
    binding *b = duckdb_init_get_bind_data(info);
    duckdb_init_set_init_data(info, allocate(sizeof(idx_t)), release);
    if (!b || duckdb_init_get_extra_info(info) != &live) duckdb_init_set_error(info, "bad local init arguments");
    else if (b->rows == -3) duckdb_init_set_error(info, "rejected in local init");
}

static bool write_payload(duckdb_vector output, idx_t start, idx_t count, int32_t bias) {
    int32_t *scores = duckdb_vector_get_data(duckdb_struct_vector_get_child(output, 0));
    duckdb_vector words = duckdb_struct_vector_get_child(output, 1);
    if (duckdb_list_vector_reserve(words, count * 2) != DuckDBSuccess ||
        duckdb_list_vector_set_size(words, count * 2) != DuckDBSuccess) return false;
    duckdb_list_entry *entries = duckdb_vector_get_data(words);
    duckdb_vector text = duckdb_list_vector_get_child(words);
    duckdb_vector_ensure_validity_writable(text);
    uint64_t *valid = duckdb_vector_get_validity(text);
    for (idx_t i = 0; i < count; ++i) {
        scores[i] = (int32_t)(start + i) + bias;
        entries[i] = (duckdb_list_entry){2*i, 2};
        duckdb_vector_assign_string_element(text, 2*i, "long string in a list");
        duckdb_vector_assign_string_element(text, 2*i+1, "café");
        duckdb_validity_set_row_validity(valid, 2*i+1, (start + i) % 3 != 0);
    }
    return true;
}

static void scan_rows(duckdb_function_info info, duckdb_data_chunk output) {
    binding *b = duckdb_function_get_bind_data(info);
    projection *p = duckdb_function_get_init_data(info);
    idx_t *start = duckdb_function_get_local_init_data(info);
    if (!b || !p || !start || p->bound != b || duckdb_function_get_extra_info(info) != &live ||
        p->count != duckdb_data_chunk_get_column_count(output)) {
        duckdb_function_set_error(info, "bad scan arguments");
        return;
    }
    if (b->rows < 0) {
        duckdb_function_set_error(info, "rejected in scan");
        return;
    }
    idx_t count = b->rows - *start;
    if (count > duckdb_vector_size()) count = duckdb_vector_size();
    for (idx_t i = 0; count && i < p->count; ++i) {
        duckdb_vector column = duckdb_data_chunk_get_vector(output, i);
        if (p->columns[i] == 0) {
            int64_t *ids = duckdb_vector_get_data(column);
            for (idx_t j = 0; j < count; ++j) ids[j] = *start + j;
        } else if (p->columns[i] != 1 || !write_payload(column, *start, count, b->bias)) {
            duckdb_function_set_error(info, "bad projection or list capacity");
            return;
        }
    }
    duckdb_data_chunk_set_size(output, count);
    *start += count;
}

static duckdb_state register_rows(duckdb_connection con, bool fixed_array) {
    duckdb_table_function f = duckdb_create_table_function();
    duckdb_table_function_set_name(f, fixed_array ? "stable_array_rows" : "stable_rows");
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type integer = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_logical_type list = duckdb_create_list_type(integer);
    duckdb_table_function_add_named_parameter(f, "heading", text);
    duckdb_table_function_add_parameter(f, integer);
    duckdb_table_function_add_named_parameter(f, "offsets", list);
    if (fixed_array) {
        duckdb_logical_type array = duckdb_create_array_type(integer, 2);
        duckdb_table_function_add_named_parameter(f, "pair", array);
        duckdb_destroy_logical_type(&array);
    }
    duckdb_destroy_logical_type(&list);
    duckdb_destroy_logical_type(&integer);
    duckdb_destroy_logical_type(&text);
    duckdb_table_function_set_extra_info(f, &live, fixed_array ? finish_array : finish);
    duckdb_table_function_set_bind(f, bind_rows);
    duckdb_table_function_set_init(f, init_rows);
    duckdb_table_function_set_local_init(f, local_rows);
    duckdb_table_function_set_function(f, scan_rows);
    duckdb_table_function_supports_projection_pushdown(f, true);
    duckdb_state status = duckdb_register_table_function(con, f);
    duckdb_destroy_table_function(&f);
    return status;
}

static void scalar_rows(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    int64_t *out = duckdb_vector_get_data(output);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(input); ++i) out[i] = 42;
}

static bool register_scalar(duckdb_connection con, const char *name) {
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_logical_type integer = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_scalar_function_set_name(f, name);
    duckdb_scalar_function_add_parameter(f, integer);
    duckdb_scalar_function_set_return_type(f, integer);
    duckdb_scalar_function_set_function(f, scalar_rows);
    duckdb_destroy_logical_type(&integer);
    duckdb_state status = duckdb_register_scalar_function(con, f);
    duckdb_destroy_scalar_function(&f);
    return status == DuckDBSuccess;
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    // Resolve table and scalar calls independently in either registration order.
    bool ok = register_scalar(con, "stable_array_rows") && register_rows(con, true) == DuckDBSuccess &&
              register_rows(con, false) == DuckDBSuccess && register_scalar(con, "stable_rows") &&
              register_scalar(con, "stem");
    if (!ok) access->set_error(info, "stable_rows registration failed");
    return ok;
}
