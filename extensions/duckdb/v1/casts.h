#ifndef IB_DUCK_V1_CASTS_H
#define IB_DUCK_V1_CASTS_H

#include "../cast_name.h"

typedef struct {
    ib_duck_function *fn;
    idx_t count;
    duckdb_cast_mode mode;
    char message[IB_ERROR_SIZE];
} cast_call;

static duckdb_cast_function create_cast_function(void) {
    handle *h = create_builder(IB_CAST);
    if (!h) return NULL;
    h->builder->cost = -1;
    h->builder->fn.desc.argc = 1;
    return &h->as.cast;
}

static void destroy_cast_function(duckdb_cast_function *fn) {
    if (fn) {
        destroy_handle((handle *)*fn);
        *fn = NULL;
    }
}

static void cast_function_set_source_type(duckdb_cast_function fn, duckdb_logical_type type) {
    BUILDER(fn);
    ib_duck_destroy_type(&d->fn.args[0]);
    d->fn.args[0] = ib_duck_clone_type(type);
    d->tags[0] = ib_duck_exact_tag(d->fn.registry, type);
}

static void cast_function_set_target_type(duckdb_cast_function fn, duckdb_logical_type type) {
    BUILDER(fn);
    ib_duck_destroy_type(&d->fn.result);
    d->fn.result = ib_duck_clone_type(type);
    d->fn.desc.result = ib_duck_exact_tag(d->fn.registry, type);
}

static void cast_function_set_function(duckdb_cast_function fn, duckdb_cast_function_t cast) {
    BUILDER(fn);
    d->fn.cast = cast;
}

static void cast_function_set_implicit_cast_cost(duckdb_cast_function fn, int64_t cost) {
    BUILDER(fn);
    d->cost = cost;
}

static void cast_function_set_extra_info(duckdb_cast_function fn, void *extra, duckdb_delete_callback_t destroy) {
    BUILDER(fn);
    set_extra(d, extra, destroy);
}

static void *cast_function_get_extra_info(duckdb_function_info info) {
    return info ? ((cast_call *)info->internal_ptr)->fn->extra : NULL;
}

static duckdb_cast_mode cast_function_get_cast_mode(duckdb_function_info info) {
    return ((cast_call *)info->internal_ptr)->mode;
}

static void cast_function_set_error(duckdb_function_info info, const char *message) {
    cast_call *ctx = info->internal_ptr;
    if (message && !ctx->message[0]) snprintf(ctx->message, sizeof(ctx->message), "%s", message);
}

static void cast_function_set_row_error(duckdb_function_info info, const char *message,
                                        idx_t row, duckdb_vector output) {
    cast_call *ctx = info->internal_ptr;
    cast_function_set_error(info, message);
    if (!output) return;
    if (row >= ctx->count || !ib_duck_vector_type(output, row + 1)) {
        ib_duck_error("invalid DuckDB cast error row");
        return;
    }
    duckdb_ext_api_v1 *api = ctx->fn->config->api;
    api->duckdb_vector_ensure_validity_writable(output);
    api->duckdb_validity_set_row_invalid(api->duckdb_vector_get_validity(output), row);
}

static int32_t invoke_cast(ib_call *call, duckdb_cast_mode mode) {
    ib_duck_function *fn = call->user;
    ib_duck_scope previous = ib_duck_enter(call->error, fn->config);
    for (idx_t offset = 0; offset < call->count && !ib_duck_failed();) {
        idx_t n = call->count - offset;
        if (n > IB_DUCK_VECTOR_SIZE) n = IB_DUCK_VECTOR_SIZE;
        duckdb_data_chunk input = NULL;
        duckdb_vector output = NULL;
        if (!ib_duck_input_slice(call, offset, n, &input) || !ib_duck_output(call, n, &output)) {
            ib_duck_error("cannot create DuckDB cast vectors");
        } else {
            cast_call ctx = {.fn = fn, .count = n, .mode = mode};
            struct _duckdb_function_info info = {&ctx};
            duckdb_vector src = fn->config->api->duckdb_data_chunk_get_vector(input, 0);
            if (!fn->cast(&info, n, src, output) && mode == DUCKDB_CAST_NORMAL)
                ib_duck_error(ctx.message[0] ? ctx.message : "DuckDB cast failed");
            if (!ib_duck_failed() && !ib_duck_store_slice(call, offset, n, output))
                ib_duck_error("cannot store DuckDB cast result");
        }
        ib_duck_free_vector(output);
        ib_duck_free_chunk(input);
        offset += n;
    }
    return ib_duck_leave(previous);
}

static int32_t normal_cast(ib_call *call) { return invoke_cast(call, DUCKDB_CAST_NORMAL); }
static int32_t try_cast(ib_call *call) { return invoke_cast(call, DUCKDB_CAST_TRY); }

static duckdb_state register_cast_function(duckdb_connection con, duckdb_cast_function fn) {
    definition *d = fn ? ((handle *)fn)->builder : NULL;
    if (!loading || !con || ((handle *)con)->owner != loading || !d || !d->fn.cast ||
        !d->fn.args[0] || !d->fn.result) return fail("incomplete DuckDB cast registration");
    if (!d->tags[0] || !d->fn.desc.result) return skip("cast", "custom cast type", 0);
    const char *from = d->tags[0] == IB_JSON ? NULL : ib_duck_type_name(d->fn.args[0]);
    const char *to = d->fn.desc.result == IB_JSON ? NULL : ib_duck_type_name(d->fn.result);
    char name[4096];
    if (!ib_cast_name(name, from, to, d->cost)) return fail("DuckDB cast aliases exceed the descriptor limit");
    definition *copy = snapshot(d, name);
    if (!copy) return DuckDBError;
    copy->fn.desc.scalar = normal_cast;
    *loading->tail = copy;
    loading->tail = &copy->next;
    loading->desc.base.count += 2;
    return DuckDBSuccess;
}

#endif
