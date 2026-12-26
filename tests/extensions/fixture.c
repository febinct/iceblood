// Built once against the public DuckDB 2.0.1 headers, without the adapter or Iceblood.
#define DUCKDB_EXTENSION_NAME fixture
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

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) return; } while (0)

static bool valid(duckdb_v2_vector_view v, idx_t row) {
    return !v.validity || (v.validity[row / 64] & (UINT64_C(1) << (row % 64)));
}

typedef struct {
    const char *name;
    DUCKDB_V2_LOGICAL_TYPE_ID id;
    size_t width;
} scalar;

static scalar functions[] = {
    {"duck_shift", DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, sizeof(int64_t)},
    {"duck_bool", DUCKDB_V2_LOGICAL_TYPE_ID_BOOLEAN, sizeof(bool)},
    {"duck_int", DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER, sizeof(int32_t)},
    {"duck_unsigned", DUCKDB_V2_LOGICAL_TYPE_ID_UBIGINT, sizeof(uint64_t)},
    {"duck_double", DUCKDB_V2_LOGICAL_TYPE_ID_DOUBLE, sizeof(double)},
    {"duck_text", DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, 0},
    {"duck_blob", DUCKDB_V2_LOGICAL_TYPE_ID_BLOB, 0},
};

static void execute(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle context, error_slot err) {
    void *user, *data;
    duckdb_v2_vector_handle arg, result;
    duckdb_v2_vector_view v, y = {0};
    idx_t count;
    CALL(scalar_function_exec_get_user_data, info, &user);
    if (!user) return fail(err, "missing function data");
    scalar *f = user;
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(scalar_function_exec_get_arg, info, 0, &arg);
    CALL(vector_get_view, arg, &v);
    if (f->id == DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER) {
        duckdb_v2_vector_handle second;
        CALL(scalar_function_exec_get_arg, info, 1, &second);
        CALL(vector_get_view, second, &y);
    }
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(vector_set_size, result, count);
    if (f->id == DUCKDB_V2_LOGICAL_TYPE_ID_UBIGINT) {
        CALL(vector_reference, result, arg);
        return;
    }
    CALL(vector_get_data_mutable, result, &data);
    duckdb_v2_arena_handle arena = NULL;
    if (!f->width) CALL(vector_get_arena, result, &arena);
    for (idx_t i = 0; i < count; ++i) {
        idx_t j = v.sel ? v.sel[i] : i;
        if (f->id == DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT) {
            int64_t x = valid(v, j) ? ((const int64_t *)v.data)[j] : 40;
            if (x == -123) return fail(err, "scalar rejected -123");
            if (x == -124) {
                // A failed optional probe belongs to its private slot, not the callback.
                duckdb_v2_config_handle config;
                duckdb_v2_error_info_handle probe = NULL;
                if (duckdb_v2_context_get_config(context, &config, &probe)) {
                    if (!probe) return fail(err, "missing private error");
                    duckdb_v2_error_info_destroy(&probe);
                }
            }
            if (x == -125) {
                duckdb_v2_factory_handle factory;
                duckdb_v2_logical_type_handle type;
                duckdb_v2_data_chunk_handle chunk;
                duckdb_v2_vector_handle temp;
                idx_t before, after, size;
                void *scratch;
                CALL(context_get_factory, context, &factory);
                CALL(vector_get_logical_type, arg, &type);
                CALL(data_chunk_create, factory, &type, 1, &chunk);
                duckdb_v2_logical_type_destroy(&type);
                CALL(data_chunk_get_vector, chunk, 0, &temp);
                CALL(data_chunk_get_capacity, chunk, &before);
                CALL(vector_reference, temp, arg);
                CALL(data_chunk_clear, chunk);
                CALL(data_chunk_get_capacity, chunk, &after);
                // The borrowed handle survives clear and no longer aliases the input.
                CALL(vector_get_size, temp, &size);
                CALL(vector_set_size, temp, 1);
                CALL(vector_get_data_mutable, temp, &scratch);
                *(int64_t *)scratch = 77;
                CALL(vector_get_view, arg, &v);
                duckdb_v2_data_chunk_destroy(&chunk);
                if (size || after < before || ((const int64_t *)v.data)[j] != x)
                    return fail(err, "chunk did not reset storage");
            }
            if (x == 3) CALL(vector_set_null, result, i);
            else ((int64_t *)data)[i] = x + 2;
        } else if (!valid(v, j)) {
            CALL(vector_set_null, result, i);
        } else if (f->id == DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER) {
            idx_t k = y.sel ? y.sel[i] : i;
            if (!valid(y, k)) CALL(vector_set_null, result, i);
            else ((int32_t *)data)[i] = ((const int32_t *)v.data)[j] - ((const int64_t *)y.data)[k];
        } else if (f->width) {
            memcpy((char *)data + f->width * i, (const char *)v.data + f->width * j, f->width);
        } else {
            duckdb_v2_bytes b = ((const duckdb_v2_bytes *)v.data)[j];
            if (b.value.pointer.length > sizeof b.value.inlined.inlined) {
                uint8_t *copy;
                CALL(arena_allocate, arena, b.value.pointer.length, &copy);
                memcpy(copy, b.value.pointer.ptr, b.value.pointer.length);
                b.value.pointer.ptr = (char *)copy;
            }
            ((duckdb_v2_bytes *)data)[i] = b;
        }
    }
}

typedef struct {
    int64_t sum;
    bool seen;
} total;

static atomic_int live;

static void close_total(void *ptr) {
    fprintf(stderr, "duck close: %d live\n", ptr == &live ? atomic_load(&live) : -1);
}

static void state_size(duckdb_v2_aggregate_function_size_info_handle info, error_slot err) {
    CALL(aggregate_function_size_set_state_size, info, sizeof(total *));
}

static void init(duckdb_v2_aggregate_function_init_info_handle info, error_slot err) {
    idx_t count;
    void **states;
    CALL(aggregate_function_init_get_state_count, info, &count);
    CALL(aggregate_function_init_get_states, info, &states);
    for (idx_t i = 0; i < count; ++i) {
        total **slot = states[i];
        *slot = calloc(1, sizeof(total));
        if (!*slot) return fail(err, "allocation failed");
        ++live;
    }
}

static void update(duckdb_v2_aggregate_function_update_info_handle info, error_slot err) {
    idx_t count, argc;
    void **states;
    duckdb_v2_vector_handle arg;
    duckdb_v2_vector_view v;
    CALL(aggregate_function_update_get_row_count, info, &count);
    CALL(aggregate_function_update_get_arg_count, info, &argc, NULL, NULL, NULL);
    if (argc != 1) return fail(err, "expected one argument");
    CALL(aggregate_function_update_get_states, info, &states);
    CALL(aggregate_function_update_get_arg, info, 0, &arg);
    CALL(vector_get_view, arg, &v);
    for (idx_t i = 0; i < count; ++i) {
        idx_t j = v.sel ? v.sel[i] : i;
        if (!valid(v, j)) continue;
        int64_t x = ((const int64_t *)v.data)[j];
        if (x == -123) return fail(err, "aggregate rejected -123");
        total *t = *(total **)states[i];
        t->sum += x;
        t->seen = true;
    }
}

static void combine(duckdb_v2_aggregate_function_combine_info_handle info, error_slot err) {
    idx_t count;
    void **sources, **targets;
    CALL(aggregate_function_combine_get_state_count, info, &count);
    CALL(aggregate_function_combine_get_sources, info, &sources);
    CALL(aggregate_function_combine_get_targets, info, &targets);
    for (idx_t i = 0; i < count; ++i) {
        total *source = *(total **)sources[i], *target = *(total **)targets[i];
        target->sum += source->sum;
        target->seen |= source->seen;
    }
}

static void finalize(duckdb_v2_aggregate_function_finalize_info_handle info, error_slot err) {
    idx_t count, offset;
    void **states, *data;
    duckdb_v2_vector_handle result;
    CALL(aggregate_function_finalize_get_state_count, info, &count);
    CALL(aggregate_function_finalize_get_states, info, &states);
    CALL(aggregate_function_finalize_get_result_offset, info, &offset);
    CALL(aggregate_function_finalize_get_result, info, &result);
    CALL(vector_set_size, result, offset + count);
    CALL(vector_get_data_mutable, result, &data);
    for (idx_t i = 0; i < count; ++i) {
        total *t = *(total **)states[i];
        if (t->seen) ((int64_t *)data)[offset + i] = t->sum;
        else CALL(vector_set_null, result, offset + i);
    }
}

static void destroy(duckdb_v2_aggregate_function_destroy_info_handle info, error_slot err) {
    idx_t count;
    void **states;
    CALL(aggregate_function_destroy_get_state_count, info, &count);
    CALL(aggregate_function_destroy_get_states, info, &states);
    for (idx_t i = 0; i < count; ++i) {
        free(*(total **)states[i]);
        --live;
    }
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, duckdb_v2_context_handle context, error_slot err) {
    duckdb_v2_factory_handle factory;
    duckdb_v2_identifier_t x = {"x", 1};
    duckdb_v2_function_signature_handle sig;
    duckdb_v2_logical_type_handle type;
    CALL(context_get_factory, context, &factory);
    for (size_t i = 0; i < sizeof functions / sizeof *functions; ++i) {
        scalar *spec = &functions[i];
        duckdb_v2_scalar_function_handle f;
        duckdb_v2_identifier_t name = {spec->name, strlen(spec->name)};
        duckdb_v2_opaque user = {.ptr = spec};
        CALL(scalar_function_create, factory, &f);
        CALL(scalar_function_set_name, f, &name);
        CALL(scalar_function_set_user_data, f, &user);
        CALL(scalar_function_get_signature, f, &sig);
        if (spec->id == DUCKDB_V2_LOGICAL_TYPE_ID_INTEGER) {
            // The positional-only x must precede standard y even when added last.
            duckdb_v2_identifier_t y = {"y", 1};
            CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, NULL, NULL, 0, &type);
            CALL(function_signature_add_parameter, sig, &y, type, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
            duckdb_v2_logical_type_destroy(&type);
        }
        CALL(factory_create_type_from_id, factory, spec->id, NULL, NULL, 0, &type);
        CALL(function_signature_add_parameter, sig, &x, type, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
        CALL(function_signature_set_return_type, sig, type);
        duckdb_v2_logical_type_destroy(&type);
        if (spec->id == DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT)
            CALL(scalar_function_set_property, f, DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING,
                 DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL);
        CALL(scalar_function_set_exec_callback, f, execute);
        CALL(extension_register_scalar_function, extension, f);
        duckdb_v2_scalar_function_destroy(&f);
    }

    duckdb_v2_aggregate_function_handle agg;
    duckdb_v2_identifier_t name = {"duck_total", 10};
    CALL(aggregate_function_create, factory, &agg);
    CALL(aggregate_function_set_name, agg, &name);
    duckdb_v2_opaque owner = {.ptr = &live, .destroy = close_total};
    CALL(aggregate_function_set_user_data, agg, &owner);
    CALL(aggregate_function_get_signature, agg, &sig);
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, NULL, NULL, 0, &type);
    CALL(function_signature_add_parameter, sig, &x, type, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(function_signature_set_return_type, sig, type);
    duckdb_v2_logical_type_destroy(&type);
    CALL(aggregate_function_set_size_callback, agg, state_size);
    CALL(aggregate_function_set_init_callback, agg, init);
    CALL(aggregate_function_set_update_callback, agg, update);
    CALL(aggregate_function_set_combine_callback, agg, combine);
    CALL(aggregate_function_set_finalize_callback, agg, finalize);
    CALL(aggregate_function_set_destroy_callback, agg, destroy);
    CALL(extension_register_aggregate_function, extension, agg);
    duckdb_v2_aggregate_function_destroy(&agg);
}
