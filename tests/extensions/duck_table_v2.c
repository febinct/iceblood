// A table extension built against DuckDB's public v2 headers.
#define DUCKDB_EXTENSION_NAME duck_table_v2
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 2
#define DUCKDB_EXTENSION_API_VERSION_MINOR 0
#define DUCKDB_EXTENSION_API_VERSION_PATCH 1
#include <duckdb_extension_v2.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

typedef duckdb_v2_error_info_handle *error_slot;
#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) return; } while (0)
#define TYPE(id) DUCKDB_V2_LOGICAL_TYPE_ID_##id

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

static const char scan[] = "duck_scan", items[] = "duck_items";
static atomic_int live, binds, opens, fetches;
// The first registration owns the second builder until its own shutdown.
static duckdb_v2_table_function_handle retained;

static void close_table(void *user) {
    if (user == scan) duckdb_v2_table_function_destroy(&retained);
    fprintf(stderr, "%s close: %d live, %d bind, %d open, %d fetch\n",
            (const char *)user, atomic_load(&live), atomic_load(&binds), atomic_load(&opens), atomic_load(&fetches));
}

static void release(void *data) {
    --live;
    free(data);
}

static duckdb_v2_opaque allocate(size_t size) {
    void *ptr = calloc(1, size);
    if (!ptr) abort();
    ++live;
    return (duckdb_v2_opaque){.ptr = ptr, .destroy = release};
}

typedef struct {
    const void *user;
    int64_t n, delta, detail;
    int64_t lengths[8];
} binding;

typedef struct {
    binding *bound;
    idx_t offset, count, columns[2];
} cursor;

#define LIST_TYPE(factory, base, list) do { \
    duckdb_v2_value_handle child; \
    CALL(value_create_type, factory, base, &child); \
    CALL(factory_create_type_from_id, factory, TYPE(LIST), NULL, &child, 1, list); \
    duckdb_v2_value_destroy(&child); \
} while (0)

static void bind_table(duckdb_v2_function_bind_info_handle info, duckdb_v2_table_function_bind_info_handle result,
                       duckdb_v2_context_handle context, error_slot err) {
    void *user;
    idx_t pos, var, named, kwargs;
    CALL(function_bind_get_user_data, info, &user);
    CALL(function_bind_get_arg_count, info, &pos, &var, &named, &kwargs);
    if ((user != scan && user != items) || var || kwargs ||
        pos != (user == scan ? 2u : 1u) || named != (user == scan ? 62u : 1u))
        return fail(err, "wrong table arguments");

    duckdb_v2_opaque data = allocate(sizeof(binding));
    binding *b = data.ptr;
    b->user = user;
    CALL(function_bind_set_bind_data, info, &data);
    int invocation = ++binds;
    if (user == items) {
        duckdb_v2_value_handle list, prefix;
        CALL(function_bind_get_arg_value, info, 1, &prefix);
        CALL(value_get_bigint, prefix, &b->delta);
        duckdb_v2_value_destroy(&prefix);
        if (b->delta < 0 || b->delta > 100000) return fail(err, "invalid item prefix");
        idx_t count;
        CALL(function_bind_get_arg_value, info, 0, &list);
        CALL(value_get_child_count, list, &count);
        if (count > 8) {
            duckdb_v2_value_destroy(&list);
            return fail(err, "too many items");
        }
        b->n = count;
        for (idx_t i = 0; i < count; ++i) {
            duckdb_v2_value_handle child;
            bool missing;
            CALL(value_get_child, list, i, &child);
            CALL(value_is_null, child, &missing);
            if (missing) b->lengths[i] = -1;
            else {
                duckdb_v2_str text;
                CALL(value_get_varchar, child, &text);
                b->lengths[i] = (int64_t)text.len + b->delta;
            }
            duckdb_v2_value_destroy(&child);
        }
        duckdb_v2_value_destroy(&list);
    } else {
        duckdb_v2_identifier_t names[] = {{"n", 1}, {"delta", 5}, {"detail", 6}};
        int64_t *args[] = {&b->n, &b->delta, &b->detail};
        for (idx_t i = 0; i < 3; ++i) {
            duckdb_v2_identifier_t name, lookup = i == 1 ? (duckdb_v2_identifier_t){"DeLtA", 5} : names[i];
            bool found, missing;
            idx_t index = 99;
            CALL(function_bind_get_arg_name, info, i, &name);
            CALL(function_bind_get_arg_index, info, &lookup, &index, &found);
            if (name.len != names[i].len || memcmp(name.ptr, names[i].ptr, name.len) ||
                found != (i != 0) || index != (i ? i : 99))
                return fail(err, "wrong table parameter order");
            duckdb_v2_logical_type_handle type;
            DUCKDB_V2_LOGICAL_TYPE_ID id;
            CALL(function_bind_get_arg_type, info, i, &type);
            CALL(logical_type_get_id, type, &id);
            duckdb_v2_logical_type_destroy(&type);
            if (id != TYPE(BIGINT)) return fail(err, "wrong table argument type");
            duckdb_v2_value_handle value;
            CALL(function_bind_get_arg_value, info, i, &value);
            CALL(value_is_null, value, &missing);
            if (!missing) CALL(value_get_bigint, value, args[i]);
            duckdb_v2_value_destroy(&value);
        }
        duckdb_v2_value_handle last;
        int64_t adjustment = 0;
        CALL(function_bind_get_arg_value, info, 63, &last);
        CALL(value_get_bigint, last, &adjustment);
        duckdb_v2_value_destroy(&last);
        b->delta += adjustment;
        if (b->n == -1) return fail(err, "rejected at bind");
        if (b->n > 100000 || b->delta > 100000) return fail(err, "scan too large");
    }

    duckdb_v2_factory_handle factory;
    duckdb_v2_logical_type_handle number;
    CALL(context_get_factory, context, &factory);
    CALL(factory_create_type_from_id, factory, TYPE(BIGINT), NULL, NULL, 0, &number);
    duckdb_v2_identifier_t name = {"row id", 6};
    if (b->n == -6 && invocation > 1) name = (duckdb_v2_identifier_t){"changed", 7};
    CALL(table_function_bind_add_result_column, result, &name, number);
    if (b->detail) {
        duckdb_v2_logical_type_handle list;
        LIST_TYPE(factory, number, &list);
        duckdb_v2_identifier_t label = {"xs", 2};
        CALL(table_function_bind_add_result_column, result, &label, list);
        duckdb_v2_logical_type_destroy(&list);
    }
    duckdb_v2_logical_type_destroy(&number);
    CALL(table_function_bind_set_cardinality, result, b->n >= 0 ? b->n : 1, false);
    CALL(table_function_bind_set_order_preservation, result, DUCKDB_V2_ORDER_PRESERVATION_INSERTION_ORDER);
}

static void init_global(duckdb_v2_table_function_init_global_info_handle info, duckdb_v2_context_handle context,
                        error_slot err) {
    (void)context;
    void *user, *bound;
    CALL(table_function_init_global_get_user_data, info, &user);
    CALL(table_function_init_global_get_bind_data, info, &bound);
    duckdb_v2_opaque state = allocate(sizeof(cursor));
    cursor *c = state.ptr;
    c->bound = bound;
    CALL(table_function_init_global_set_global_state, info, &state);
    ++opens;
    if (!bound || c->bound->user != user) return fail(err, "missing global bind data");
    if (c->bound->n == -2) return fail(err, "rejected at global init");
    CALL(table_function_init_global_set_max_threads, info, 1);
    CALL(table_function_init_global_get_column_count, info, &c->count);
    if (!c->count || c->count > 2) return fail(err, "unexpected projection");
    for (idx_t i = 0; i < c->count; ++i)
        CALL(table_function_init_global_get_column_index, info, i, &c->columns[i]);
}

static void init_local(duckdb_v2_table_function_init_local_info_handle info, duckdb_v2_context_handle context,
                       error_slot err) {
    (void)context;
    void *user, *bound, *global;
    idx_t count, column;
    CALL(table_function_init_local_get_user_data, info, &user);
    CALL(table_function_init_local_get_bind_data, info, &bound);
    CALL(table_function_init_local_get_global_state, info, &global);
    cursor *c = global;
    if (!c || c->bound != bound || user != scan) return fail(err, "missing local bind data");
    duckdb_v2_opaque state = allocate(sizeof(cursor *));
    *(cursor **)state.ptr = c;
    CALL(table_function_init_local_set_local_state, info, &state);
    if (c->bound->n == -3) return fail(err, "rejected at local init");
    CALL(table_function_init_local_get_column_count, info, &count);
    if (count != c->count) return fail(err, "wrong local column count");
    for (idx_t i = 0; i < count; ++i) {
        CALL(table_function_init_local_get_column_index, info, i, &column);
        if (column != c->columns[i]) return fail(err, "wrong local column");
    }
}

static void execute(duckdb_v2_table_function_exec_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    void *user, *bound, *global, *local;
    CALL(table_function_exec_get_user_data, info, &user);
    CALL(table_function_exec_get_bind_data, info, &bound);
    CALL(table_function_exec_get_global_state, info, &global);
    CALL(table_function_exec_get_local_state, info, &local);
    cursor *c = global;
    binding *b = bound;
    if (!c || c->bound != b || b->user != user || (user == scan ? !local || *(cursor **)local != c : local != NULL))
        return fail(err, "missing scan state");
    ++fetches;
    if (b->n == -4 || (b->n == -5 && c->offset)) return fail(err, "rejected at fetch");
    duckdb_v2_data_chunk_handle chunk;
    idx_t capacity, count, vectors;
    CALL(table_function_exec_get_output_chunk, info, &chunk);
    CALL(data_chunk_get_capacity, chunk, &capacity);
    CALL(data_chunk_get_vector_count, chunk, &vectors);
    CALL(table_function_exec_get_column_count, info, &count);
    if (!capacity || count != c->count || vectors != count) return fail(err, "wrong output chunk");
    idx_t rows = (b->n < 0 ? 5000 : b->n) - c->offset;
    if (rows > capacity) rows = capacity;
    // Short chunks that cross the host's batch boundaries.
    if (rows > 1379) rows = 1379;
    for (idx_t j = 0; j < count; ++j) {
        idx_t column, size;
        duckdb_v2_vector_handle vector;
        CALL(table_function_exec_get_column_index, info, j, &column);
        if (column != c->columns[j]) return fail(err, "wrong output column");
        CALL(data_chunk_get_vector, chunk, j, &vector);
        CALL(vector_get_size, vector, &size);
        if (size) return fail(err, "chunk was not reset");
        if (!rows) continue;
        CALL(vector_set_size, vector, rows);
        void *values;
        CALL(vector_get_data_mutable, vector, &values);
        if (column == 0) {
            for (idx_t i = 0; i < rows; ++i) {
                idx_t row = c->offset + i;
                if (user == items && b->lengths[row] < 0) CALL(vector_set_null, vector, i);
                else ((int64_t *)values)[i] = user == items ? b->lengths[row] : b->delta + (int64_t)row;
            }
        } else {
            if (column != 1 || !b->detail) return fail(err, "invalid projected column");
            duckdb_v2_vector_handle child;
            void *elements;
            CALL(vector_get_child, vector, 0, &child);
            CALL(vector_set_size, child, rows * 2);
            CALL(vector_get_data_mutable, child, &elements);
            for (idx_t i = 0; i < rows; ++i) {
                idx_t row = c->offset + i;
                ((duckdb_v2_list_entry *)values)[i] = (duckdb_v2_list_entry){2*i, row % 5 == 1 ? 0 : 2};
                if (row % 5 == 2) CALL(vector_set_null, vector, i);
                ((int64_t *)elements)[2*i] = b->delta + (int64_t)row;
                CALL(vector_set_null, child, 2*i + 1);
            }
        }
    }
    c->offset += rows;
}

static void partition_data(duckdb_v2_table_function_partition_data_info_handle info,
                           duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    bool required;
    CALL(table_function_partition_data_requires_batch_index, info, &required);
    if (required) CALL(table_function_partition_data_set_batch_index, info, (idx_t)fetches);
}

static void echo(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    (void)context;
    duckdb_v2_vector_handle input, output;
    CALL(scalar_function_exec_get_arg, info, 0, &input);
    CALL(scalar_function_exec_get_result, info, &output);
    CALL(vector_reference, output, input);
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, duckdb_v2_context_handle context, error_slot err) {
    duckdb_v2_factory_handle factory;
    CALL(context_get_factory, context, &factory);
    const char *bad = getenv("ICEBLOOD_TEST_BAD_TABLE");
    for (int nested = 0; nested <= 1; ++nested) {
        duckdb_v2_table_function_handle table;
        duckdb_v2_function_signature_handle sig;
        const char *text = nested ? items : scan;
        duckdb_v2_identifier_t name = {text, strlen(text)};
        duckdb_v2_opaque user = {.ptr = (void *)text, .destroy = close_table};
        CALL(table_function_create, factory, &table);
        CALL(table_function_set_name, table, &name);
        CALL(table_function_set_user_data, table, &user);
        CALL(table_function_get_signature, table, &sig);
        duckdb_v2_logical_type_handle number;
        CALL(factory_create_type_from_id, factory, TYPE(BIGINT), NULL, NULL, 0, &number);
        if (nested) {
            duckdb_v2_identifier_t words = {"words", 5}, prefix = {"prefix", 6};
            duckdb_v2_logical_type_handle string, list;
            CALL(factory_create_type_from_id, factory, TYPE(VARCHAR), NULL, NULL, 0, &string);
            LIST_TYPE(factory, string, &list);
            duckdb_v2_logical_type_destroy(&string);
            CALL(function_signature_add_parameter, sig, &words, list, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
            duckdb_v2_logical_type_destroy(&list);
            CALL(function_signature_add_parameter, sig, &prefix, number, NULL,
                 DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY);
            if (bad) CALL(function_signature_set_return_type, sig, number);
        } else {
            // Declare the parameters out of order and destroy the defaults immediately.
            duckdb_v2_identifier_t names[] = {{"detail", 6}, {"delta", 5}, {"n", 1}};
            DUCKDB_V2_FUNCTION_PARAMETER_KIND kinds[] = {DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY,
                DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY};
            int64_t defaults[] = {0, 7, 2};
            for (idx_t i = 0; i < 3; ++i) {
                duckdb_v2_value_handle value;
                CALL(value_create_bigint, factory, defaults[i], &value);
                CALL(function_signature_add_parameter, sig, &names[i], number, value, kinds[i]);
                duckdb_v2_value_destroy(&value);
            }
            if (bad && !strcmp(bad, "order")) {
                duckdb_v2_identifier_t extra = {"extra", 5};
                CALL(function_signature_add_parameter, sig, &extra, number, NULL,
                     DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
            }
            // A real telemetry reader takes more arguments than a scalar.
            // Exercise the highest presence bit as well as omitted defaults.
            if (!bad || strcmp(bad, "order")) {
                for (int i = 3; i < 64; ++i) {
                    char label[16];
                    int length = snprintf(label, sizeof(label), "option%d", i);
                    duckdb_v2_identifier_t option = {label, (idx_t)length};
                    duckdb_v2_value_handle zero;
                    CALL(value_create_bigint, factory, 0, &zero);
                    CALL(function_signature_add_parameter, sig, &option, number, zero,
                         DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY);
                    duckdb_v2_value_destroy(&zero);
                }
            }
            CALL(table_function_set_partition_data_callback, table, partition_data);
            CALL(table_function_set_init_local_callback, table, init_local);
            CALL(table_function_set_projection_pushdown, table, true);
        }
        duckdb_v2_logical_type_destroy(&number);
        CALL(table_function_set_bind_callback, table, bind_table);
        CALL(table_function_set_init_global_callback, table, init_global);
        CALL(table_function_set_exec_callback, table, execute);
        DUCKDB_V2_ERROR registration = duckdb_v2_extension_register_table_function(extension, table, err);
        if (nested && !registration) retained = table;
        else duckdb_v2_table_function_destroy(&table);
        if (registration) return;
    }

    // A scalar with a default parameter must not prevent the two scans from loading.
    duckdb_v2_qname_handle qname;
    duckdb_v2_str spelling = {"BIGINT", 6};
    duckdb_v2_logical_type_handle number;
    CALL(qname_parse, &spelling, &qname);
    CALL(factory_create_type_from_name, factory, qname, NULL, NULL, 0, &number);
    duckdb_v2_qname_destroy(&qname);
    duckdb_v2_scalar_function_handle fn;
    duckdb_v2_function_signature_handle signature;
    duckdb_v2_identifier_t name = {"duck_defaulted", 14}, arg = {"x", 1};
    duckdb_v2_value_handle zero;
    CALL(value_create_bigint, factory, 0, &zero);
    CALL(scalar_function_create, factory, &fn);
    CALL(scalar_function_set_name, fn, &name);
    CALL(scalar_function_get_signature, fn, &signature);
    CALL(function_signature_add_parameter, signature, &arg, number, zero, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
    CALL(function_signature_set_return_type, signature, number);
    CALL(scalar_function_set_exec_callback, fn, echo);
    CALL(extension_register_scalar_function, extension, fn);
    duckdb_v2_scalar_function_destroy(&fn);
    duckdb_v2_logical_type_destroy(&number);
    duckdb_v2_value_destroy(&zero);
}
