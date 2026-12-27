// The same unsigned C extension runs in DuckDB and Iceblood.
#define DUCKDB_EXTENSION_NAME duck_nested_v2
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 2
#define DUCKDB_EXTENSION_API_VERSION_MINOR 0
#define DUCKDB_EXTENSION_API_VERSION_PATCH 1
#include <duckdb_extension_v2.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

typedef duckdb_v2_error_info_handle *error_slot;
typedef duckdb_v2_logical_type_handle type;
typedef duckdb_v2_vector_handle vector;
typedef duckdb_v2_value_handle value;
typedef duckdb_v2_list_entry entry;
typedef duckdb_v2_scalar_function_exec_info_handle scalar_info;
typedef duckdb_v2_context_handle context_handle;

#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) return; } while (0)
#define TEXT(s) (duckdb_v2_str){s, sizeof(s) - 1}

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

static bool valid(duckdb_v2_vector_view v, idx_t row) {
    return !v.validity || (v.validity[row / 64] & (UINT64_C(1) << (row % 64)));
}

static void echo(scalar_info info, context_handle context, error_slot err) {
    (void)context;
    vector arg, result, pairs, lists, rows;
    idx_t count;
    CALL(scalar_function_exec_get_arg, info, 0, &arg);
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(vector_reference, result, arg);
    // A map exposes one structural child, a vector of (key, value) pairs.
    CALL(vector_get_child_count, result, &count);
    if (count != 1) return fail(err, "expected a map");
    CALL(vector_get_child, result, 0, &pairs);
    CALL(vector_get_child_count, pairs, &count);
    if (count != 2) return fail(err, "expected key and value");
    CALL(vector_get_child, pairs, 1, &lists);
    CALL(vector_get_child, lists, 0, &rows);
    type row, items;
    value param;
    duckdb_v2_identifier_t name;
    DUCKDB_V2_LOGICAL_TYPE_ID id;
    CALL(vector_get_logical_type, rows, &row);
    CALL(logical_type_get_param_count, row, &count);
    CALL(logical_type_get_param, row, 1, &name, &param);
    if (count != 2 || name.len != 5 || memcmp(name.ptr, "items", 5)) return fail(err, "missing items field");
    duckdb_v2_logical_type_destroy(&row);
    CALL(value_get_type, param, &items);
    duckdb_v2_value_destroy(&param);
    CALL(logical_type_get_id, items, &id);
    duckdb_v2_logical_type_destroy(&items);
    if (id != DUCKDB_V2_LOGICAL_TYPE_ID_LIST) return fail(err, "expected list field");
}

// Construct a nested map from a list column, releasing each copied input
// before using its parent. MAP values, unlike vectors, alternate keys and values.
static void wrap(scalar_info info, context_handle context, error_slot err) {
    duckdb_v2_factory_handle factory;
    vector arg, result;
    idx_t count;
    CALL(context_get_factory, context, &factory);
    CALL(scalar_function_exec_get_arg, info, 0, &arg);
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, result, count);
    duckdb_v2_identifier_t names[] = {TEXT("label"), TEXT("items")};
    value key;
    type text;
    CALL(value_create_varchar, factory, &TEXT("a long café label"), &key);
    CALL(value_get_logical_type, key, &text);
    for (idx_t i = 0; i < count; ++i) {
        value fields[] = {key, NULL}, rows[2], list, map, child, missing;
        type row_type, list_type;
        CALL(vector_get_value, arg, i, &fields[1]);
        CALL(value_create_struct, factory, names, fields, 2, &rows[0]);
        duckdb_v2_value_destroy(&fields[1]);
        CALL(value_get_logical_type, rows[0], &row_type);
        CALL(value_create_null, factory, row_type, &rows[1]);
        CALL(value_create_list, factory, row_type, rows, 2, &list);
        duckdb_v2_logical_type_destroy(&row_type);
        duckdb_v2_value_destroy(&rows[0]);
        duckdb_v2_value_destroy(&rows[1]);
        CALL(value_get_logical_type, list, &list_type);
        CALL(value_create_map, factory, text, list_type, &key, &list, 1, &map);
        duckdb_v2_logical_type_destroy(&list_type);
        duckdb_v2_value_destroy(&list);
        CALL(vector_set_value, result, i, map);
        idx_t children;
        CALL(value_get_child_count, map, &children);
        CALL(value_get_child, map, 1, &child);
        duckdb_v2_value_destroy(&map);
        CALL(value_get_child, child, 1, &missing);
        duckdb_v2_value_destroy(&child);
        bool is_null;
        CALL(value_is_null, missing, &is_null);
        duckdb_v2_value_destroy(&missing);
        if (children != 2 || !is_null) return fail(err, "expected a NULL struct");
    }
    duckdb_v2_value_destroy(&key);
    duckdb_v2_logical_type_destroy(&text);
}

// Check the physical leaf layouts before round-tripping through the cell API.
static void leaves(scalar_info info, context_handle context, error_slot err) {
    (void)context;
    vector arg, result, child;
    idx_t count;
    CALL(scalar_function_exec_get_arg, info, 0, &arg);
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, result, count);
    if (!count) return;
    duckdb_v2_vector_view v;
#define LEAF(i, T, name) \
    CALL(vector_get_child, arg, i, &child); \
    CALL(vector_get_view, child, &v); \
    if (!valid(v, v.sel ? v.sel[0] : 0)) return fail(err, "unexpected NULL leaf"); \
    T name = ((const T *)v.data)[v.sel ? v.sel[0] : 0]
    LEAF(0, int8_t, tiny);
    LEAF(1, int16_t, d4);
    LEAF(2, int32_t, d9);
    LEAF(3, int64_t, d18);
    LEAF(4, duckdb_v2_hugeint_t, d38);
    LEAF(5, duckdb_v2_hugeint_t, uuid);
    LEAF(6, duckdb_v2_interval_t, interval);
    LEAF(7, duckdb_v2_uhugeint_t, wide);
    LEAF(13, int64_t, seconds);
    LEAF(14, int64_t, millis);
#undef LEAF
    if (seconds != -2 || millis != 1250 || tiny != -128 || d4 != -1234 || d9 != 123456789 || d18 != -123456789012345678LL ||
        d38.upper != 1 || d38.lower != 1 || (uint64_t)uuid.upper != UINT64_C(0x8011223344556677) ||
        uuid.lower != UINT64_C(0x8899aabbccddeeff) || interval.months != 3 || interval.days != -2 ||
        interval.micros != -10 || wide.upper != UINT64_MAX || wide.lower != UINT64_MAX)
        return fail(err, "wrong nested leaf representation");
    for (idx_t i = 0; i < count; ++i) {
        value row;
        CALL(vector_get_value, arg, i, &row);
        value sec, ms;
        int64_t s, m;
        CALL(value_get_child, row, 13, &sec);
        CALL(value_get_child, row, 14, &ms);
        CALL(value_get_timestamp_sec, sec, &s);
        CALL(value_get_timestamp_ms, ms, &m);
        duckdb_v2_value_destroy(&sec);
        duckdb_v2_value_destroy(&ms);
        if (s != seconds || m != millis) return fail(err, "timestamp child unit mismatch");
        CALL(vector_set_value, result, i, row);
        duckdb_v2_value_destroy(&row);
    }
}

static void plus_millis(scalar_info info, context_handle context, error_slot err) {
    duckdb_v2_factory_handle factory;
    vector arg, result;
    idx_t count;
    CALL(context_get_factory, context, &factory);
    CALL(scalar_function_exec_get_arg, info, 0, &arg);
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, result, count);
    for (idx_t i = 0; i < count; ++i) {
        value v;
        bool missing;
        CALL(vector_get_value, arg, i, &v);
        CALL(value_is_null, v, &missing);
        int64_t seconds = 0;
        if (!missing) { CALL(value_get_timestamp_sec, v, &seconds); }
        duckdb_v2_value_destroy(&v);
        if (missing) { CALL(vector_set_null, result, i); continue; }
        if (seconds < -1000000 || seconds > 1000000) return fail(err, "unexpected seconds");
        CALL(value_create_timestamp_ms, factory, seconds * 1000 + 123, &v);
        CALL(vector_set_value, result, i, v);
        duckdb_v2_value_destroy(&v);
    }
}

static void triplet(scalar_info info, context_handle context, error_slot err) {
    duckdb_v2_factory_handle factory;
    duckdb_v2_data_chunk_handle scratch, copy;
    vector arg, result, lists, child;
    duckdb_v2_vector_view v;
    type list_type;
    idx_t count;
    CALL(context_get_factory, context, &factory);
    CALL(scalar_function_exec_get_arg, info, 0, &arg);
    CALL(vector_flatten, arg);
    CALL(vector_get_view, arg, &v);
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_get_logical_type, result, &list_type);
    type arg_type;
    CALL(vector_get_logical_type, arg, &arg_type);
    type columns[] = {list_type, arg_type};
    CALL(data_chunk_create, factory, columns, 2, &scratch);
    duckdb_v2_logical_type_destroy(&arg_type);
    duckdb_v2_logical_type_destroy(&list_type);
    CALL(data_chunk_get_vector, scratch, 0, &lists);
    CALL(vector_set_size, lists, count);
    CALL(vector_get_child, lists, 0, &child);
    CALL(vector_set_size, child, count * 3);
    void *entries, *data;
    CALL(vector_get_data_mutable, lists, &entries);
    CALL(vector_get_data_mutable, child, &data);
    idx_t malformed = count, populated = count;
    for (idx_t i = 0; i < count; ++i) {
        idx_t j = v.sel ? v.sel[i] : i;
        if (!valid(v, j)) {
            CALL(vector_set_null, lists, i);
            continue;
        }
        int64_t x = ((const int64_t *)v.data)[j];
        if (x == -999) malformed = i;
        if (x) populated = i;
        ((entry *)entries)[i] = (entry){3 * i, x ? 3 : 0};
        ((int64_t *)data)[3 * i] = x;
        CALL(vector_set_null, child, 3 * i + 1);
        ((int64_t *)data)[3 * i + 2] = 42;
    }
    // Neither mutating the child nor resetting its parent may change a deep copy.
    // Size only the first column. Its count also governs raw writes to its sibling.
    vector other_column;
    void *raw;
    CALL(data_chunk_get_vector, scratch, 1, &other_column);
    CALL(vector_get_data_mutable, other_column, &raw);
    for (idx_t i = 0; i < count; ++i) ((int64_t *)raw)[i] = 42;
    CALL(data_chunk_copy, factory, scratch, &copy);
    CALL(data_chunk_get_vector, copy, 1, &other_column);
    idx_t copied;
    CALL(vector_get_size, other_column, &copied);
    CALL(vector_get_data_mutable, other_column, &raw);
    if (copied != count || (copied && ((int64_t *)raw)[copied - 1] != 42))
        return fail(err, "chunk copy lost a secondary column");
    if (populated < count) ((int64_t *)data)[3 * populated] = -1;
    CALL(data_chunk_clear, scratch);
    CALL(data_chunk_get_vector, scratch, 0, &lists);
    CALL(vector_get_child, lists, 0, &child);
    idx_t size;
    CALL(vector_get_size, child, &size);
    duckdb_v2_data_chunk_destroy(&scratch);
    if (size) return fail(err, "child still populated after clear");
    CALL(data_chunk_get_vector, copy, 0, &lists);
    if (malformed < count) {
        // Only the adapter test requests an invalid offset.
        CALL(vector_get_data_mutable, lists, &entries);
        ((entry *)entries)[malformed].offset = UINT64_MAX;
    }
    CALL(vector_reference, result, lists);
    // Replacing a list appends to the child. Both handles must see its new
    // cardinality whether the write went through the original or its alias.
    if (malformed == count && populated < count) {
        vector alias[] = {lists, result};
        value saved;
        CALL(vector_get_value, lists, populated, &saved);
        for (idx_t i = 0; i < 2; ++i) {
            idx_t n, other;
            CALL(vector_set_value, alias[i], populated, saved);
            CALL(vector_get_child, alias[i], 0, &child);
            CALL(vector_get_size, child, &n);
            CALL(vector_get_child, alias[1 - i], 0, &child);
            CALL(vector_get_size, child, &other);
            if (n != other) return fail(err, "stale child size through list reference");
        }
        duckdb_v2_value_destroy(&saved);
    }
    duckdb_v2_data_chunk_destroy(&copy);
}

typedef struct {
    int64_t low, high;
    bool seen;
} bounds;

static atomic_int live;

static void close_bounds(void *ptr) {
    fprintf(stderr, "duck_nested close: %d live\n", ptr == &live ? atomic_load(&live) : -1);
}

static void state_size(duckdb_v2_aggregate_function_size_info_handle info, error_slot err) {
    CALL(aggregate_function_size_set_state_size, info, sizeof(bounds));
}

static void init(duckdb_v2_aggregate_function_init_info_handle info, error_slot err) {
    idx_t count;
    void **states;
    CALL(aggregate_function_init_get_state_count, info, &count);
    CALL(aggregate_function_init_get_states, info, &states);
    for (idx_t i = 0; i < count; ++i) *(bounds *)states[i] = (bounds){0};
    live += count;
}

static void add(bounds *state, int64_t x) {
    if (!state->seen || x < state->low) state->low = x;
    if (!state->seen || x > state->high) state->high = x;
    state->seen = true;
}

static void update(duckdb_v2_aggregate_function_update_info_handle info, error_slot err) {
    idx_t count;
    void **states;
    vector arg, child;
    duckdb_v2_vector_view lists, items;
    CALL(aggregate_function_update_get_row_count, info, &count);
    CALL(aggregate_function_update_get_states, info, &states);
    CALL(aggregate_function_update_get_arg, info, 0, &arg);
    CALL(vector_get_view, arg, &lists);
    CALL(vector_get_child, arg, 0, &child);
    CALL(vector_get_view, child, &items);
    for (idx_t i = 0; i < count; ++i) {
        idx_t j = lists.sel ? lists.sel[i] : i;
        if (!valid(lists, j)) continue;
        entry list = ((const entry *)lists.data)[j];
        for (idx_t k = list.offset; k < list.offset + list.length; ++k) {
            idx_t pos = items.sel ? items.sel[k] : k;
            if (!valid(items, pos)) continue;
            int64_t x = ((const int64_t *)items.data)[pos];
            if (x == -123) return fail(err, "rejected nested element");
            add(states[i], x);
        }
    }
}

static void combine(duckdb_v2_aggregate_function_combine_info_handle info, error_slot err) {
    idx_t count;
    void **sources, **targets;
    CALL(aggregate_function_combine_get_state_count, info, &count);
    CALL(aggregate_function_combine_get_sources, info, &sources);
    CALL(aggregate_function_combine_get_targets, info, &targets);
    for (idx_t i = 0; i < count; ++i) {
        const bounds *source = sources[i];
        if (source->seen) {
            add(targets[i], source->low);
            add(targets[i], source->high);
        }
    }
}

static void finalize(duckdb_v2_aggregate_function_finalize_info_handle info, error_slot err) {
    idx_t count, offset;
    void **states, *entries, *data;
    vector result, child;
    CALL(aggregate_function_finalize_get_state_count, info, &count);
    CALL(aggregate_function_finalize_get_states, info, &states);
    CALL(aggregate_function_finalize_get_result_offset, info, &offset);
    CALL(aggregate_function_finalize_get_result, info, &result);
    CALL(vector_set_size, result, offset + count);
    CALL(vector_get_child, result, 0, &child);
    CALL(vector_set_size, child, 2 * (offset + count));
    CALL(vector_get_data_mutable, result, &entries);
    CALL(vector_get_data_mutable, child, &data);
    for (idx_t i = 0; i < count; ++i) {
        const bounds *state = states[i];
        idx_t j = offset + i;
        if (!state->seen) {
            CALL(vector_set_null, result, j);
            continue;
        }
        ((entry *)entries)[j] = (entry){2 * j, 2};
        ((int64_t *)data)[2 * j] = state->low;
        ((int64_t *)data)[2 * j + 1] = state->high;
    }
}

static void destroy(duckdb_v2_aggregate_function_destroy_info_handle info, error_slot err) {
    idx_t count;
    CALL(aggregate_function_destroy_get_state_count, info, &count);
    live -= count;
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, context_handle context, error_slot err) {
    duckdb_v2_factory_handle factory;
    duckdb_v2_identifier_t x = TEXT("x");
    duckdb_v2_function_signature_handle sig;
    type bigint, numbers, text, rows, map, rich, parsed;
    value params[2];
    CALL(context_get_factory, context, &factory);
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, NULL, NULL, 0, &bigint);
    CALL(value_create_type, factory, bigint, &params[0]);
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_LIST, NULL, params, 1, &numbers);
    duckdb_v2_value_destroy(&params[0]);
    CALL(factory_create_type_from_text, factory, &TEXT("STRUCT(label VARCHAR, items BIGINT[])[]"), &rows);
    bool equal;
    CALL(factory_create_type_from_text, factory, &TEXT("STRUCT(Label VARCHAR, Items BIGINT[])[]"), &parsed);
    CALL(logical_type_is_equal, parsed, rows, &equal);
    duckdb_v2_logical_type_destroy(&parsed);
    if (!equal) return fail(err, "struct fields should compare case-insensitively");
    CALL(factory_create_type_from_text, factory, &TEXT("VARCHAR"), &text);
    // Read a MAP built through physical vectors, bypassing the value constructor.
    type mapping;
    CALL(factory_create_type_from_text, factory, &TEXT("MAP(BIGINT, BIGINT)"), &mapping);
    duckdb_v2_data_chunk_handle scratch;
    type layout[] = {mapping, numbers};
    CALL(data_chunk_create, factory, layout, 2, &scratch);
    duckdb_v2_logical_type_destroy(&mapping);
    vector pairs, keys, vals, col, other;
    void *raw;
    CALL(data_chunk_get_vector, scratch, 0, &col);
    CALL(vector_set_size, col, 1);
    CALL(vector_get_data_mutable, col, &raw);
    ((entry *)raw)[0] = (entry){0, 2};
    CALL(vector_get_child, col, 0, &pairs);
    CALL(vector_set_size, pairs, 2);
    CALL(vector_get_child, pairs, 0, &keys);
    CALL(vector_get_child, pairs, 1, &vals);
    CALL(vector_get_data_mutable, vals, &raw);
    ((int64_t *)raw)[0] = 1;
    ((int64_t *)raw)[1] = 2;
    CALL(vector_get_data_mutable, keys, &raw);
    ((int64_t *)raw)[0] = ((int64_t *)raw)[1] = 7;
    value cell = NULL;
    duckdb_v2_error_info_handle bad = NULL;
    DUCKDB_V2_ERROR status = duckdb_v2_vector_get_value(col, 0, &cell, &bad);
    duckdb_v2_error_info_destroy(&bad);
    if (status != DUCKDB_V2_ERROR_INPUT_INVALID || cell) return fail(err, "duplicate map key accepted");
    ((int64_t *)raw)[1] = 8;
    CALL(vector_get_value, col, 0, &cell);
    duckdb_v2_value_destroy(&cell);
    CALL(data_chunk_get_vector, scratch, 1, &other);
    CALL(vector_set_size, other, 1);
    CALL(value_create_null, factory, text, &cell);
    CALL(vector_set_value, other, 0, cell);
    duckdb_v2_value_destroy(&cell);
    CALL(vector_get_value, other, 0, &cell);
    bool missing;
    CALL(value_is_null, cell, &missing);
    if (!missing) return fail(err, "typed NULL lost");
    duckdb_v2_value_destroy(&cell);
    duckdb_v2_data_chunk_destroy(&scratch);
    CALL(value_create_type, factory, text, &params[0]);
    CALL(value_create_type, factory, rows, &params[1]);
    duckdb_v2_logical_type_destroy(&text);
    duckdb_v2_logical_type_destroy(&rows);
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_MAP, NULL, params, 2, &map);
    duckdb_v2_value_destroy(&params[0]);
    duckdb_v2_value_destroy(&params[1]);
    CALL(factory_create_type_from_text, factory,
         &TEXT("STRUCT(t TINYINT, d4 DECIMAL(4,1), d9 DECIMAL(9,2), d18 DECIMAL(18,3), d38 DECIMAL(38,0), "
               "u UUID, iv INTERVAL, w UHUGEINT, h HUGEINT, b BLOB, ts TIMESTAMP_NS, f FLOAT, x UBIGINT, "
               "seconds TIMESTAMP_S, millis TIMESTAMP_MS)"), &rich);
    char buffer[512];
    idx_t length;
    CALL(logical_type_to_text, rich, buffer, sizeof buffer, &length);
    duckdb_v2_str rendered = {buffer, length};
    CALL(factory_create_type_from_text, factory, &rendered, &parsed);
    CALL(logical_type_is_equal, parsed, rich, &equal);
    duckdb_v2_logical_type_destroy(&parsed);
    if (!equal) return fail(err, "nested type did not round-trip");
    type sec, ms;
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_TIMESTAMP_SEC, NULL, NULL, 0, &sec);
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_TIMESTAMP_MS, NULL, NULL, 0, &ms);
    struct {
        duckdb_v2_identifier_t name;
        type arg, result;
        duckdb_v2_scalar_function_exec_callback_fn callback;
    } functions[] = {
        {TEXT("duck_plus_millis"), sec, ms, plus_millis},
        {TEXT("duck_nested_leaves"), rich, rich, leaves},
        {TEXT("duck_nested_echo"), map, map, echo},
        {TEXT("duck_nested_wrap"), numbers, map, wrap},
        {TEXT("duck_nested_triplet"), bigint, numbers, triplet},
    };
    for (size_t i = 0; i < sizeof functions / sizeof *functions; ++i) {
        duckdb_v2_scalar_function_handle f;
        CALL(scalar_function_create, factory, &f);
        CALL(scalar_function_set_name, f, &functions[i].name);
        CALL(scalar_function_get_signature, f, &sig);
        CALL(function_signature_add_parameter, sig, &x, functions[i].arg, NULL,
             DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
        CALL(function_signature_set_return_type, sig, functions[i].result);
        CALL(scalar_function_set_property, f, DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING,
             DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL);
        CALL(scalar_function_set_exec_callback, f, functions[i].callback);
        CALL(extension_register_scalar_function, extension, f);
        duckdb_v2_scalar_function_destroy(&f);
    }
    duckdb_v2_logical_type_destroy(&sec);
    duckdb_v2_logical_type_destroy(&ms);
    duckdb_v2_logical_type_destroy(&rich);
    duckdb_v2_logical_type_destroy(&map);
    duckdb_v2_logical_type_destroy(&bigint);

    duckdb_v2_aggregate_function_handle agg;
    duckdb_v2_opaque owner = {.ptr = &live, .destroy = close_bounds};
    CALL(aggregate_function_create, factory, &agg);
    CALL(aggregate_function_set_name, agg, &TEXT("duck_nested_bounds"));
    CALL(aggregate_function_set_user_data, agg, &owner);
    CALL(aggregate_function_get_signature, agg, &sig);
    CALL(function_signature_add_parameter, sig, &x, numbers, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(function_signature_set_return_type, sig, numbers);
    duckdb_v2_logical_type_destroy(&numbers);
    CALL(aggregate_function_set_size_callback, agg, state_size);
    CALL(aggregate_function_set_init_callback, agg, init);
    CALL(aggregate_function_set_update_callback, agg, update);
    CALL(aggregate_function_set_combine_callback, agg, combine);
    CALL(aggregate_function_set_finalize_callback, agg, finalize);
    CALL(aggregate_function_set_destroy_callback, agg, destroy);
    CALL(extension_register_aggregate_function, extension, agg);
    duckdb_v2_aggregate_function_destroy(&agg);
}
