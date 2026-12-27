// Exercise recursive DuckDB types, values and vectors through the stable ABI.
#define DUCKDB_EXTENSION_NAME duck_nested_v1
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 1
#define DUCKDB_EXTENSION_API_VERSION_MINOR 5
#define DUCKDB_EXTENSION_API_VERSION_PATCH 6
#include <duckdb_extension.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

static void echo(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    duckdb_vector_reference_vector(output, duckdb_data_chunk_get_vector(input, 0));
}

// Build a MAP(VARCHAR, STRUCT(label VARCHAR, items BIGINT[])[]) from its result type.
// Every child has to survive destruction of the handle that supplied it.
static void constant(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)input;
    duckdb_logical_type map = duckdb_vector_get_column_type(output);
    duckdb_logical_type key = duckdb_map_type_key_type(map);
    duckdb_logical_type rows = duckdb_map_type_value_type(map);
    duckdb_logical_type row = duckdb_list_type_child_type(rows);
    duckdb_destroy_logical_type(&rows);
    char *name = duckdb_struct_type_child_name(row, 1);
    bool ok = duckdb_get_type_id(key) == DUCKDB_TYPE_VARCHAR && duckdb_struct_type_child_count(row) == 2 &&
              name && !strcmp(name, "items");
    duckdb_free(name);
    duckdb_destroy_logical_type(&key);
    duckdb_logical_type items = duckdb_struct_type_child_type(row, 1);
    duckdb_logical_type number = duckdb_list_type_child_type(items);
    duckdb_destroy_logical_type(&items);

    duckdb_value values[] = {duckdb_create_int64(-7), duckdb_create_null_value()};
    duckdb_value fields[] = {duckdb_create_varchar("constant string"), duckdb_create_list_value(number, values, 2)};
    duckdb_destroy_logical_type(&number);
    duckdb_destroy_value(&values[0]);
    duckdb_destroy_value(&values[1]);
    duckdb_value record = duckdb_create_struct_value(row, fields);
    duckdb_destroy_value(&fields[0]);
    duckdb_destroy_value(&fields[1]);
    duckdb_value list = duckdb_create_list_value(row, &record, 1);
    duckdb_destroy_value(&record);
    duckdb_destroy_logical_type(&row);
    duckdb_value k = duckdb_create_varchar("a");
    duckdb_value m = duckdb_create_map_value(map, &k, &list, 1);
    duckdb_destroy_value(&k);
    duckdb_destroy_value(&list);
    duckdb_destroy_logical_type(&map);

    ok &= duckdb_get_map_size(m) == 1;
    k = duckdb_get_map_key(m, 0);
    list = duckdb_get_map_value(m, 0);
    duckdb_vector_reference_value(output, m);
    duckdb_destroy_value(&m);
    char *text = duckdb_get_varchar(k);
    ok &= text && !strcmp(text, "a");
    duckdb_free(text);
    duckdb_destroy_value(&k);
    record = duckdb_get_list_child(list, 0);
    duckdb_destroy_value(&list);
    list = duckdb_get_struct_child(record, 1);
    duckdb_destroy_value(&record);
    ok &= duckdb_get_list_size(list) == 2;
    duckdb_value first = duckdb_get_list_child(list, 0), second = duckdb_get_list_child(list, 1);
    duckdb_destroy_value(&list);
    ok &= duckdb_get_int64(first) == -7 && duckdb_is_null_value(second);
    duckdb_destroy_value(&first);
    duckdb_destroy_value(&second);
    if (!ok) duckdb_scalar_function_set_error(info, "nested value round trip failed");
}

static void make_row(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    idx_t count = duckdb_data_chunk_get_size(input);
    int64_t *xs = duckdb_vector_get_data(duckdb_data_chunk_get_vector(input, 0));
    duckdb_vector label = duckdb_struct_vector_get_child(output, 0);
    duckdb_vector items = duckdb_struct_vector_get_child(output, 1);
    if (duckdb_list_vector_reserve(items, count * 3) != DuckDBSuccess ||
        duckdb_list_vector_set_size(items, count * 3) != DuckDBSuccess ||
        duckdb_list_vector_get_size(items) != count * 3) {
        duckdb_scalar_function_set_error(info, "could not grow nested list");
        return;
    }
    duckdb_list_entry *entries = duckdb_vector_get_data(items);
    duckdb_vector child = duckdb_list_vector_get_child(items);
    int64_t *data = duckdb_vector_get_data(child);
    duckdb_vector_ensure_validity_writable(child);
    uint64_t *valid = duckdb_vector_get_validity(child);
    for (idx_t i = 0; i < count; ++i) {
        const char *s = xs[i] % 2 ? "a string longer than twelve bytes" : "café";
        duckdb_vector_assign_string_element_len(label, i, s, strlen(s));
        entries[i] = (duckdb_list_entry){3 * i, 3};
        data[3 * i] = xs[i];
        duckdb_validity_set_row_invalid(valid, 3 * i + 1);
        data[3 * i + 2] = 10;
    }
}

// Reverse twice, copying back in two pieces to append to a nonempty list child.
static void copy_rows(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    duckdb_vector arg = duckdb_data_chunk_get_vector(input, 0);
    idx_t count = duckdb_data_chunk_get_size(input), split = count / 2;
    duckdb_logical_type type = duckdb_vector_get_column_type(arg);
    duckdb_vector scratch = duckdb_create_vector(type, count);
    duckdb_destroy_logical_type(&type);
    duckdb_selection_vector sel = duckdb_create_selection_vector(count);
    sel_t *indices = duckdb_selection_vector_get_data_ptr(sel);
    for (idx_t i = 0; i < count; ++i) indices[i] = count - 1 - i;
    duckdb_vector_copy_sel(arg, scratch, sel, count, 0, 0);
    if (split) duckdb_vector_copy_sel(scratch, output, sel, split, 0, 0);
    duckdb_vector_copy_sel(scratch, output, sel, count, split, split);
    duckdb_destroy_selection_vector(sel);
    duckdb_destroy_vector(&scratch);
}

static bool bigint_child(duckdb_value v, int64_t expected) {
    bool ok = v && duckdb_get_type_id(duckdb_get_value_type(v)) == DUCKDB_TYPE_BIGINT &&
              duckdb_get_int64(v) == expected;
    duckdb_destroy_value(&v);
    return ok;
}

// Constructors cast each child to the declared type before testing key uniqueness.
static void casts(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    duckdb_logical_type n = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_logical_type row = duckdb_create_struct_type((duckdb_logical_type[]){n, n}, (const char *[]){"x", "y"}, 2);
    duckdb_logical_type map = duckdb_create_map_type(n, n);
    duckdb_value values[] = {duckdb_create_int32(2), duckdb_create_varchar("3")};
    duckdb_value list = duckdb_create_list_value(n, values, 2);
    duckdb_value record = duckdb_create_struct_value(row, values);
    duckdb_value pairs = duckdb_create_map_value(map, values, values, 2);
    bool ok = list && record && pairs;
    for (idx_t i = 0; ok && i < 2; ++i) {
        ok = bigint_child(duckdb_get_list_child(list, i), i + 2) &&
             bigint_child(duckdb_get_struct_child(record, i), i + 2) &&
             bigint_child(duckdb_get_map_key(pairs, i), i + 2) &&
             bigint_child(duckdb_get_map_value(pairs, i), i + 2);
    }
    duckdb_destroy_value(&list);
    duckdb_destroy_value(&record);
    duckdb_destroy_value(&pairs);
    duckdb_destroy_value(&values[1]);
    values[1] = duckdb_create_varchar("2");
    pairs = duckdb_create_map_value(map, values, values, 2);
    ok &= !pairs;
    duckdb_destroy_value(&pairs);
    duckdb_destroy_value(&values[1]);
    values[1] = duckdb_create_varchar("bad");
    list = duckdb_create_list_value(n, values, 2);
    record = duckdb_create_struct_value(row, values);
    pairs = duckdb_create_map_value(map, values, values, 2);
    ok &= !list && !record && !pairs;
    duckdb_destroy_value(&list);
    duckdb_destroy_value(&record);
    duckdb_destroy_value(&pairs);
    duckdb_destroy_value(&values[0]);
    duckdb_destroy_value(&values[1]);
    duckdb_destroy_logical_type(&map);
    duckdb_destroy_logical_type(&row);
    duckdb_destroy_logical_type(&n);
    if (!ok) duckdb_scalar_function_set_error(info, "nested value conversion failed");
    duckdb_vector_reference_vector(output, duckdb_data_chunk_get_vector(input, 0));
}

// Iceblood rejects oversized reserves before allocation and checks child bounds
// without wrapping offset + length. Neither malformed case runs in DuckDB.
static void broken(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    int64_t *xs = duckdb_vector_get_data(duckdb_data_chunk_get_vector(input, 0));
    duckdb_list_entry *entries = duckdb_vector_get_data(output);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(input); ++i) {
        if (xs[i] == 2) {
            if (duckdb_list_vector_reserve(output, UINT64_C(1) << 58) == DuckDBSuccess)
                duckdb_scalar_function_set_error(info, "unexpected reserve success");
            return;
        }
        entries[i] = (duckdb_list_entry){UINT64_MAX, 2};
    }
}

// A 4095-node type fits, its next doubling does not. Destroy each source
// before reusing the cloned pair and report the last accepted tree size.
static void nodes(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    duckdb_logical_type type = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    int64_t n = 1;
    for (int i = 0; i < 12; ++i) {
        duckdb_logical_type next = duckdb_create_map_type(type, type);
        duckdb_destroy_logical_type(&type);
        if (!next) break;
        type = next;
        n = n * 2 + 1;
    }
    if (type) duckdb_destroy_logical_type(&type);
    int64_t *result = duckdb_vector_get_data(output);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(input); ++i) result[i] = n;
}

static bool scalar(duckdb_connection con, const char *name, duckdb_logical_type arg, duckdb_logical_type result,
                   duckdb_scalar_function_t callback) {
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(f, name);
    duckdb_scalar_function_add_parameter(f, arg);
    duckdb_scalar_function_set_return_type(f, result);
    duckdb_scalar_function_set_function(f, callback);
    duckdb_state status = duckdb_register_scalar_function(con, f);
    duckdb_destroy_scalar_function(&f);
    return status == DuckDBSuccess;
}

// Expose the actual vector unit, so inverse scaling errors cannot cancel.
static void ticks(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    void *src = duckdb_vector_get_data(duckdb_data_chunk_get_vector(input, 0));
    memcpy(duckdb_vector_get_data(output), src, sizeof(int64_t) * duckdb_data_chunk_get_size(input));
}

static void list_lengths(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    idx_t n = duckdb_data_chunk_get_size(input);
    int64_t *out = duckdb_vector_get_data(output);
    memcpy(out, duckdb_vector_get_data(duckdb_data_chunk_get_vector(input, 0)), n * sizeof(*out));
    for (idx_t j = 1; j < duckdb_data_chunk_get_column_count(input); ++j) {
        duckdb_vector vector = duckdb_data_chunk_get_vector(input, j);
        duckdb_logical_type type = duckdb_vector_get_column_type(vector);
        duckdb_logical_type child = duckdb_list_type_child_type(type);
        bool concrete = child && duckdb_get_type_id(child) != DUCKDB_TYPE_ANY;
        duckdb_destroy_logical_type(&child);
        duckdb_destroy_logical_type(&type);
        if (!concrete) {
            duckdb_scalar_function_set_error(info, "missing concrete list type");
            return;
        }
        duckdb_list_entry *entries = duckdb_vector_get_data(vector);
        for (idx_t i = 0; i < n; ++i) out[i] += entries[i].length;
    }
}

static bool signatures(duckdb_connection con, duckdb_logical_type number) {
    duckdb_type units[] = {DUCKDB_TYPE_TIMESTAMP_S, DUCKDB_TYPE_TIMESTAMP_MS, DUCKDB_TYPE_TIMESTAMP};
    duckdb_scalar_function_set set = duckdb_create_scalar_function_set("v1_ticks");
    bool ok = true;
    for (idx_t i = 0; i < 3; ++i) {
        duckdb_logical_type type = duckdb_create_logical_type(units[i]);
        duckdb_scalar_function f = duckdb_create_scalar_function();
        duckdb_scalar_function_set_name(f, "v1_ticks");
        duckdb_scalar_function_add_parameter(f, type);
        duckdb_scalar_function_set_return_type(f, number);
        duckdb_scalar_function_set_function(f, ticks);
        ok = ok && duckdb_add_scalar_function_to_set(set, f) == DuckDBSuccess;
        duckdb_destroy_scalar_function(&f);
        if (i < 2) ok = ok && scalar(con, i ? "v1_ms" : "v1_sec", number, type, ticks);
        duckdb_destroy_logical_type(&type);
    }
    ok = ok && duckdb_register_scalar_function_set(con, set) == DuckDBSuccess;
    duckdb_destroy_scalar_function_set(&set);
    duckdb_logical_type any = duckdb_create_logical_type(DUCKDB_TYPE_ANY);
    duckdb_logical_type lists = duckdb_create_list_type(any);
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(f, "v1_list_lengths");
    duckdb_scalar_function_add_parameter(f, number);
    duckdb_scalar_function_set_varargs(f, lists);
    duckdb_scalar_function_set_return_type(f, number);
    duckdb_scalar_function_set_function(f, list_lengths);
    ok = ok && duckdb_register_scalar_function(con, f) == DuckDBSuccess;
    duckdb_destroy_scalar_function(&f);
    duckdb_destroy_logical_type(&lists);
    duckdb_destroy_logical_type(&any);
    return ok;
}

typedef struct { int64_t total, n; } stats;
static atomic_int live;

static idx_t state_size(duckdb_function_info info) {
    (void)info;
    return sizeof(stats);
}

static void init(duckdb_function_info info, duckdb_aggregate_state state) {
    (void)info;
    *(stats *)state = (stats){0};
    ++live;
}

static void update(duckdb_function_info info, duckdb_data_chunk input, duckdb_aggregate_state *states) {
    duckdb_vector list = duckdb_data_chunk_get_vector(input, 0);
    duckdb_vector child = duckdb_list_vector_get_child(list);
    duckdb_list_entry *entries = duckdb_vector_get_data(list);
    uint64_t *present = duckdb_vector_get_validity(list), *valid = duckdb_vector_get_validity(child);
    int64_t *data = duckdb_vector_get_data(child);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(input); ++i) {
        if (present && !duckdb_validity_row_is_valid(present, i)) continue;
        stats *s = (stats *)states[i];
        for (idx_t j = 0; j < entries[i].length; ++j) {
            idx_t k = entries[i].offset + j;
            if (valid && !duckdb_validity_row_is_valid(valid, k)) continue;
            if (data[k] == -123) {
                duckdb_aggregate_function_set_error(info, "rejected nested element");
                return;
            }
            s->total += data[k];
            ++s->n;
        }
    }
}

static void combine(duckdb_function_info info, duckdb_aggregate_state *source,
                    duckdb_aggregate_state *target, idx_t count) {
    (void)info;
    for (idx_t i = 0; i < count; ++i) {
        stats *from = (stats *)source[i], *to = (stats *)target[i];
        to->total += from->total;
        to->n += from->n;
    }
}

static void finalize(duckdb_function_info info, duckdb_aggregate_state *states, duckdb_vector result,
                     idx_t count, idx_t offset) {
    (void)info;
    duckdb_vector total = duckdb_struct_vector_get_child(result, 0);
    int64_t *sums = duckdb_vector_get_data(total);
    int64_t *counts = duckdb_vector_get_data(duckdb_struct_vector_get_child(result, 1));
    duckdb_vector_ensure_validity_writable(total);
    for (idx_t i = 0; i < count; ++i) {
        stats *s = (stats *)states[i];
        if (!s->n) duckdb_validity_set_row_invalid(duckdb_vector_get_validity(total), offset + i);
        sums[offset + i] = s->total;
        counts[offset + i] = s->n;
    }
}

static void destroy(duckdb_aggregate_state *states, idx_t count) {
    (void)states;
    live -= (int)count;
}

static void close_stats(void *ptr) {
    fprintf(stderr, "nested_v1 close: %d live\n", ptr == &live ? atomic_load(&live) : -1);
}

static bool aggregate(duckdb_connection con, duckdb_logical_type list, duckdb_logical_type number) {
    duckdb_logical_type result = duckdb_create_struct_type((duckdb_logical_type[]){number, number},
                                                           (const char *[]){"total", "n"}, 2);
    duckdb_aggregate_function f = duckdb_create_aggregate_function();
    duckdb_aggregate_function_set_name(f, "v1_stats");
    duckdb_aggregate_function_add_parameter(f, list);
    duckdb_aggregate_function_set_return_type(f, result);
    duckdb_destroy_logical_type(&result);
    duckdb_aggregate_function_set_extra_info(f, &live, close_stats);
    duckdb_aggregate_function_set_functions(f, state_size, init, update, combine, finalize);
    duckdb_aggregate_function_set_destructor(f, destroy);
    duckdb_state status = duckdb_register_aggregate_function(con, f);
    duckdb_destroy_aggregate_function(&f);
    return status == DuckDBSuccess;
}

static void rich(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    (void)info;
    (void)input;
    duckdb_value fields[] = {
        duckdb_create_uuid((duckdb_uhugeint){0x8899aabbccddeeffULL, 0x0011223344556677ULL}),
        duckdb_create_decimal((duckdb_decimal){4, 1, {(uint64_t)-9999, -1}}),
        duckdb_create_decimal((duckdb_decimal){9, 2, {123456789, 0}}),
        duckdb_create_decimal((duckdb_decimal){18, 3, {123456789012345678, 0}}),
        duckdb_create_decimal((duckdb_decimal){38, 4, {1, 1}}),
        duckdb_create_hugeint((duckdb_hugeint){0, -1}),
        duckdb_create_uhugeint((duckdb_uhugeint){UINT64_MAX, UINT64_MAX}),
        duckdb_create_interval((duckdb_interval){3, -2, -10})
    };
    duckdb_logical_type type = duckdb_vector_get_column_type(output);
    duckdb_value value = duckdb_create_struct_value(type, fields);
    duckdb_destroy_logical_type(&type);
    for (int i = 0; i < 8; ++i) duckdb_destroy_value(&fields[i]);
    duckdb_vector_reference_value(output, value);
    duckdb_destroy_value(&value);
}

static bool rich_result(duckdb_connection con, duckdb_logical_type number) {
    duckdb_logical_type types[] = {
        duckdb_create_logical_type(DUCKDB_TYPE_UUID), duckdb_create_decimal_type(4, 1),
        duckdb_create_decimal_type(9, 2), duckdb_create_decimal_type(18, 3), duckdb_create_decimal_type(38, 4),
        duckdb_create_logical_type(DUCKDB_TYPE_HUGEINT), duckdb_create_logical_type(DUCKDB_TYPE_UHUGEINT),
        duckdb_create_logical_type(DUCKDB_TYPE_INTERVAL)
    };
    const char *names[] = {"id", "d4", "d9", "d18", "d38", "h", "u", "iv"};
    duckdb_logical_type row = duckdb_create_struct_type(types, names, 8);
    for (int i = 0; i < 8; ++i) duckdb_destroy_logical_type(&types[i]);
    bool ok = scalar(con, "v1_rich", number, row, rich);
    duckdb_destroy_logical_type(&row);
    return ok;
}

static bool leaves(duckdb_connection con) {
    duckdb_logical_type key = duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT);
    duckdb_logical_type types[] = {duckdb_create_logical_type(DUCKDB_TYPE_DATE),
                                   duckdb_create_logical_type(DUCKDB_TYPE_TINYINT),
                                   duckdb_create_logical_type(DUCKDB_TYPE_FLOAT),
                                   duckdb_create_logical_type(DUCKDB_TYPE_BLOB)};
    duckdb_logical_type row = duckdb_create_struct_type(types, (const char *[]){"d", "b", "f", "bin"}, 4);
    for (int i = 0; i < 4; ++i) duckdb_destroy_logical_type(&types[i]);
    duckdb_logical_type map = duckdb_create_map_type(key, row);
    duckdb_destroy_logical_type(&key);
    duckdb_destroy_logical_type(&row);
    bool ok = scalar(con, "v1_leaves", map, map, echo);
    duckdb_destroy_logical_type(&map);
    return ok;
}

static bool reset_children(duckdb_logical_type rows, duckdb_logical_type text) {
    duckdb_data_chunk chunk = duckdb_create_data_chunk(&rows, 1);
    duckdb_vector list = duckdb_data_chunk_get_vector(chunk, 0);
    duckdb_vector record = duckdb_list_vector_get_child(list);
    duckdb_vector label = duckdb_struct_vector_get_child(record, 0);
    duckdb_data_chunk_reset(chunk);
    bool ok = duckdb_list_vector_get_child(list) == record && duckdb_struct_vector_get_child(record, 0) == label;
    duckdb_vector alias = duckdb_create_vector(text, 1);
    if (ok && duckdb_list_vector_reserve(list, 4096) == DuckDBSuccess) {
        duckdb_vector_reference_vector(alias, label);
        duckdb_data_chunk_reset(chunk);
        ok = duckdb_list_vector_reserve(list, 4096) == DuckDBSuccess;
        if (ok) {
            label = duckdb_struct_vector_get_child(duckdb_list_vector_get_child(list), 0);
            duckdb_vector_assign_string_element(label, 4095, "last");
            duckdb_string_t *data = duckdb_vector_get_data(label);
            ok = duckdb_string_t_length(data[4095]) == 4;
        }
    } else ok = false;
    duckdb_destroy_vector(&alias);
    duckdb_destroy_data_chunk(&chunk);
    return ok;
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    duckdb_logical_type number = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type items = duckdb_create_list_type(number);
    duckdb_logical_type row = duckdb_create_struct_type((duckdb_logical_type[]){text, items},
                                                        (const char *[]){"label", "items"}, 2);
    duckdb_logical_type rows = duckdb_create_list_type(row);
    duckdb_logical_type map = duckdb_create_map_type(text, rows);
    bool ok = reset_children(rows, text) && scalar(con, "v1_echo", map, map, echo) && scalar(con, "v1_constant", number, map, constant) &&
              scalar(con, "v1_row", number, row, make_row) && scalar(con, "v1_broken", number, items, broken) &&
              scalar(con, "v1_copy", row, row, copy_rows) && scalar(con, "v1_nodes", number, number, nodes) &&
              scalar(con, "v1_casts", number, number, casts) && aggregate(con, items, number) &&
              leaves(con) && rich_result(con, number) && signatures(con, number);
    duckdb_destroy_logical_type(&map);
    duckdb_destroy_logical_type(&rows);
    duckdb_destroy_logical_type(&row);
    duckdb_destroy_logical_type(&items);
    duckdb_destroy_logical_type(&number);
    duckdb_destroy_logical_type(&text);
    if (!ok) access->set_error(info, "nested v1 registration failed");
    return ok;
}
