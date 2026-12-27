// Bind a constant offset, then use it from a worker-local scalar state.
#define DUCKDB_EXTENSION_NAME duck_bind_v1
#include <duckdb_extension.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

typedef struct {
    int64_t offset;
    idx_t connection;
} binding;

typedef struct {
    binding *bound;
    idx_t chunks;
} local;

static atomic_int live, copies, starts, calls;

static void *allocate(size_t size) {
    ++live;
    return calloc(1, size);
}

static void release(void *data) {
    --live;
    free(data);
}

static void *copy_binding(void *data) {
    binding *copy = allocate(sizeof(*copy));
    *copy = *(binding *)data;
    ++copies;
    return copy;
}

static void close_function(void *data) {
    fprintf(stderr, "v1 bind close: %d live, %d copies, %d starts, %d calls\n",
            data == &live ? atomic_load(&live) : -1, atomic_load(&copies), atomic_load(&starts), atomic_load(&calls));
}

static void bind_offset(duckdb_bind_info info) {
    if (duckdb_scalar_function_bind_get_extra_info(info) != &live ||
        duckdb_scalar_function_bind_get_argument_count(info) != 2 ||
        duckdb_scalar_function_bind_get_argument(info, 2)) {
        duckdb_scalar_function_bind_set_error(info, "wrong bind arguments");
        return;
    }
    binding *b = allocate(sizeof(*b));
    duckdb_scalar_function_set_bind_data(info, b, release);
    duckdb_scalar_function_set_bind_data_copy(info, copy_binding);
    duckdb_client_context ctx = NULL;
    duckdb_scalar_function_get_client_context(info, &ctx);
    if (!ctx) {
        duckdb_scalar_function_bind_set_error(info, "missing bind context");
        return;
    }
    b->connection = duckdb_client_context_get_connection_id(ctx);
    duckdb_expression x = duckdb_scalar_function_bind_get_argument(info, 0);
    duckdb_logical_type type = duckdb_expression_return_type(x);
    bool valid = type && duckdb_get_type_id(type) == DUCKDB_TYPE_BIGINT;
    duckdb_destroy_logical_type(&type);
    duckdb_destroy_expression(&x);

    duckdb_expression arg = duckdb_scalar_function_bind_get_argument(info, 1);
    duckdb_value first = NULL, second = NULL;
    duckdb_error_data error = duckdb_expression_fold(ctx, arg, &first);
    if (!error) error = duckdb_expression_fold(ctx, arg, &second);
    bool folded = duckdb_expression_is_foldable(arg);
    duckdb_destroy_expression(&arg);
    duckdb_destroy_client_context(&ctx);
    if (!valid || x || arg || ctx) duckdb_scalar_function_bind_set_error(info, "bad argument or context");
    else if (!folded && !first && !second) duckdb_scalar_function_bind_set_error(info, "offset must be constant");
    else if (error || !first || !second || first == second)
        duckdb_scalar_function_bind_set_error(info, "bad expression fold");
    else {
        duckdb_destroy_value(&first);
        b->offset = duckdb_is_null_value(second) ? 42 : duckdb_get_int64(second);
        if (b->offset == 123) duckdb_scalar_function_bind_set_error(info, "offset rejected in bind");
    }
    duckdb_destroy_error_data(&error);
    duckdb_destroy_value(&first);
    duckdb_destroy_value(&second);
}

static void init_offset(duckdb_init_info info) {
    ++starts;
    local *state = allocate(sizeof(*state));
    duckdb_scalar_function_init_set_state(info, state, release);
    state->bound = duckdb_scalar_function_init_get_bind_data(info);
    duckdb_client_context ctx = NULL;
    duckdb_scalar_function_init_get_client_context(info, &ctx);
    if (duckdb_scalar_function_init_get_extra_info(info) != &live || !state->bound || !ctx ||
        duckdb_client_context_get_connection_id(ctx) != state->bound->connection)
        duckdb_scalar_function_init_set_error(info, "wrong init context");
    else if (state->bound->offset == 124) duckdb_scalar_function_init_set_error(info, "offset rejected in init");
    duckdb_destroy_client_context(&ctx);
}

static void apply_offset(duckdb_function_info info, duckdb_data_chunk args, duckdb_vector output) {
    ++calls;
    local *state = duckdb_scalar_function_get_state(info);
    binding *b = duckdb_scalar_function_get_bind_data(info);
    if (!state || !b || state->bound != b || duckdb_scalar_function_get_extra_info(info) != &live) {
        duckdb_scalar_function_set_error(info, "wrong local state");
        return;
    }
    if (b->offset == 125) {
        duckdb_scalar_function_set_error(info, "offset rejected in execution");
        return;
    }
    ++state->chunks;
    duckdb_vector input = duckdb_data_chunk_get_vector(args, 0);
    int64_t *in = duckdb_vector_get_data(input);
    uint64_t *valid = duckdb_vector_get_validity(input);
    int64_t *out = duckdb_vector_get_data(output);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(args); ++i)
        out[i] = (valid && !duckdb_validity_row_is_valid(valid, i) ? 0 : in[i]) + b->offset;
}

static void arity(duckdb_function_info info, duckdb_data_chunk args, duckdb_vector output) {
    idx_t n = duckdb_data_chunk_get_column_count(args);
    if (n == 3) {
        duckdb_logical_type t = duckdb_vector_get_column_type(duckdb_data_chunk_get_vector(args, 2));
        if (duckdb_get_type_id(t) != DUCKDB_TYPE_LIST) duckdb_scalar_function_set_error(info, "missing ANY list");
        duckdb_destroy_logical_type(&t);
    }
    int64_t *out = duckdb_vector_get_data(output);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(args); ++i) out[i] = (int64_t)n;
}

static void json_copy(duckdb_function_info info, duckdb_data_chunk args, duckdb_vector output) {
    duckdb_vector src = duckdb_data_chunk_get_vector(args, 0);
    duckdb_logical_type t = duckdb_vector_get_column_type(src);
    char *name = duckdb_logical_type_get_alias(t);
    if (!name || strcmp(name, "JSON")) duckdb_scalar_function_set_error(info, "missing JSON alias");
    duckdb_free(name);
    duckdb_destroy_logical_type(&t);
    duckdb_vector_reference_vector(output, src);
}

static bool cast_offset(duckdb_function_info info, idx_t n, duckdb_vector input, duckdb_vector output) {
    int64_t *in = duckdb_vector_get_data(input), *out = duckdb_vector_get_data(output);
    bool ok = true;
    for (idx_t i = 0; i < n; ++i) {
        if (in[i] < 0) {
            duckdb_cast_function_set_row_error(info, "negative offset", i, output);
            ok = false;
        } else out[i] = in[i] + (duckdb_cast_function_get_cast_mode(info) == DUCKDB_CAST_TRY ? 2 : 1);
    }
    return ok;
}

static bool signatures(duckdb_connection con) {
    duckdb_logical_type any = duckdb_create_logical_type(DUCKDB_TYPE_ANY);
    duckdb_logical_type number = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_scalar_function fn = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(fn, "stable_arity");
    duckdb_scalar_function_add_parameter(fn, any);
    duckdb_scalar_function_set_varargs(fn, any);
    duckdb_scalar_function_set_return_type(fn, number);
    duckdb_scalar_function_set_function(fn, arity);
    bool ok = duckdb_register_scalar_function(con, fn) == DuckDBSuccess;
    duckdb_destroy_scalar_function(&fn);
    duckdb_destroy_logical_type(&any);

    duckdb_logical_type json = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type_set_alias(json, "JSON");
    fn = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(fn, "stable_json");
    duckdb_scalar_function_add_parameter(fn, json);
    duckdb_scalar_function_set_return_type(fn, json);
    duckdb_scalar_function_set_function(fn, json_copy);
    ok &= duckdb_register_scalar_function(con, fn) == DuckDBSuccess;
    duckdb_destroy_scalar_function(&fn);
    duckdb_destroy_logical_type(&json);

    duckdb_logical_type offset = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_logical_type_set_alias(offset, "stable_offset");
    ok &= duckdb_register_logical_type(con, offset, NULL) == DuckDBSuccess;
    duckdb_cast_function cast = duckdb_create_cast_function();
    duckdb_cast_function_set_source_type(cast, number);
    duckdb_cast_function_set_target_type(cast, offset);
    duckdb_cast_function_set_function(cast, cast_offset);
    ok &= duckdb_register_cast_function(con, cast) == DuckDBSuccess;
    duckdb_destroy_cast_function(&cast);
    duckdb_destroy_logical_type(&offset);
    duckdb_destroy_logical_type(&number);
    return ok;
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    duckdb_scalar_function fn = duckdb_create_scalar_function();
    duckdb_scalar_function_set_name(fn, "stable_bound");
    duckdb_logical_type type = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_scalar_function_add_parameter(fn, type);
    duckdb_scalar_function_add_parameter(fn, type);
    duckdb_scalar_function_set_return_type(fn, type);
    duckdb_destroy_logical_type(&type);
    duckdb_scalar_function_set_extra_info(fn, &live, close_function);
    duckdb_scalar_function_set_special_handling(fn);
    duckdb_scalar_function_set_volatile(fn);
    duckdb_scalar_function_set_bind(fn, bind_offset);
    duckdb_scalar_function_set_init(fn, init_offset);
    duckdb_scalar_function_set_function(fn, apply_offset);
    duckdb_scalar_function_set set = duckdb_create_scalar_function_set("stable_bound");
    bool ok = duckdb_add_scalar_function_to_set(set, fn) == DuckDBSuccess;
    duckdb_destroy_scalar_function(&fn);
    if (ok) ok = duckdb_register_scalar_function_set(con, set) == DuckDBSuccess;
    duckdb_destroy_scalar_function_set(&set);
    if (ok) ok = signatures(con);
    if (!ok) access->set_error(info, "stable_bound registration failed");
    return ok;
}
