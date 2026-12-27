// DuckDB v2 sees an array of states. Iceblood gives us one group at a time,
// so every row in an update refers to the same state. The host owns the group.
#include "callbacks.h"
#include "vectors.h"

#include <stdio.h>
#include <stdlib.h>

typedef struct {
    ib_duck_function *fn;
    void *bind;
    idx_t size;
    void *state;
    void *source;
    void **rows;
    idx_t count;
    duckdb_v2_data_chunk_handle args;
    duckdb_v2_vector_handle result;
} aggregate_call;

// Each phase has a distinct handle type, even for otherwise identical getters.
#define DATA_GETTERS(X, phase) \
    X(phase, user_data, void *, ctx->fn->user.ptr) \
    X(phase, bind_data, void *, ctx->bind)

#define STATE_GETTERS(X, phase) \
    DATA_GETTERS(X, phase) \
    X(phase, state_count, idx_t, 1) \
    X(phase, states, void **, &ctx->state)

#define AGGREGATE_GETTERS(X) \
    DATA_GETTERS(X, size) \
    STATE_GETTERS(X, init) \
    DATA_GETTERS(X, update) \
    X(update, row_count, idx_t, ctx->count) \
    X(update, states, void **, ctx->rows) \
    DATA_GETTERS(X, combine) \
    X(combine, state_count, idx_t, 1) \
    X(combine, sources, void **, &ctx->source) \
    X(combine, targets, void **, &ctx->state) \
    STATE_GETTERS(X, finalize) \
    X(finalize, result, duckdb_v2_vector_handle, ctx->result) \
    X(finalize, result_offset, idx_t, 0) \
    STATE_GETTERS(X, destroy)

#define DEFINE_GETTER(phase, name, type, value) \
    static DUCKDB_V2_ERROR phase##_get_##name(duckdb_v2_aggregate_function_##phase##_info_handle info, \
                                              type *out, duckdb_v2_error_info_handle *err) { \
        aggregate_call *ctx = info ? info->internal_ptr : NULL; \
        if (!ctx || !out) return ib_duck_error(err, "invalid aggregate " #phase " " #name " argument"); \
        *out = (value); \
        return DUCKDB_V2_ERROR_NONE; \
    }
AGGREGATE_GETTERS(DEFINE_GETTER)
#undef DEFINE_GETTER

static DUCKDB_V2_ERROR size_set_state_size(duckdb_v2_aggregate_function_size_info_handle info,
                                           idx_t size, duckdb_v2_error_info_handle *err) {
    aggregate_call *ctx = info ? info->internal_ptr : NULL;
    if (!ctx || !size || size > PTRDIFF_MAX) return ib_duck_error(err, "invalid aggregate state size");
    ctx->size = size;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR update_get_arg_count(duckdb_v2_aggregate_function_update_info_handle info,
                                            idx_t *fixed, idx_t *variadic, idx_t *named, idx_t *kwargs,
                                            duckdb_v2_error_info_handle *err) {
    aggregate_call *ctx = info ? info->internal_ptr : NULL;
    if (!ctx) return ib_duck_error(err, "invalid aggregate update handle");
    if (fixed) *fixed = ctx->fn->positional;
    if (variadic) *variadic = ctx->fn->variadic;
    if (named) *named = ctx->fn->desc.argc - ctx->fn->positional - ctx->fn->variadic;
    if (kwargs) *kwargs = ctx->fn->keywords.count;
    return DUCKDB_V2_ERROR_NONE;
}

static DUCKDB_V2_ERROR update_get_arg(duckdb_v2_aggregate_function_update_info_handle info, idx_t index,
                                      duckdb_v2_vector_handle *out, duckdb_v2_error_info_handle *err) {
    aggregate_call *ctx = info ? info->internal_ptr : NULL;
    if (!ctx || !out || index >= ctx->fn->desc.argc + ctx->fn->keywords.count) return ib_duck_error(err, "invalid aggregate argument index");
    *out = ib_duck_arg(ctx->args, index);
    return DUCKDB_V2_ERROR_NONE;
}

// Only aggregates with a bind callback can vary their state size. For these,
// the host owns a fixed-size header, and the size callback runs after bind.
typedef struct {
    duckdb_v2_opaque bind;
    idx_t size;
    void *state;
} bound_group;

static DUCKDB_V2_ERROR bind_set_return_type(duckdb_v2_aggregate_function_bind_info_handle info,
                                             type_handle type, error_handle *err) {
    ib_duck_function *fn = info ? info->internal_ptr : NULL;
    if (!fn || !type) return ib_duck_error(err, "invalid DuckDB aggregate result type");
    if (!ib_same_type(fn->result, ib_logical(type)))
        return ib_duck_unsupported(err, "DuckDB aggregate bind cannot change the declared result type");
    return DUCKDB_V2_ERROR_NONE;
}

static int32_t bind_group(ib_call *call, aggregate_call *ctx) {
    ib_duck_function *fn = ctx->fn;
    bound_group *group = call->state;
    ib_registry view;
    // Omitted defaults are available even for an empty group.
    ib_duck_bind_input input = {fn, call->args, call->other ? *(const uint64_t *)call->other : 0,
                                ib_input_types(fn, call, &view),
                                fn->positional, fn->defaults, &group->bind};
    if (!input.types) return 0;
    struct _duckdb_v2_function_bind_info args = {&input};
    struct _duckdb_v2_aggregate_function_bind_info result = {fn};
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    fn->aggregate_bind(&args, &result, fn->context, &err);
    if (!ib_duck_finish(call, &err)) return 0;

    ctx->bind = group->bind.ptr;
    struct _duckdb_v2_aggregate_function_size_info info = {ctx};
    ib_duck_error_slot size_slot = {0};
    err = ib_duck_begin(&size_slot);
    fn->size(&info, &err);
    if (!ib_duck_finish(call, &err)) return 0;
    if (!ctx->size) {
        snprintf(call->error, IB_ERROR_SIZE, "aggregate size callback did not set a state size");
        return 0;
    }
    group->size = ctx->size;
    ctx->state = group->state = calloc(1, ctx->size);
    if (!ctx->state) snprintf(call->error, IB_ERROR_SIZE, "cannot allocate bound DuckDB aggregate state");
    return ctx->state != NULL;
}

static void free_group(bound_group *group) {
    free(group->state);
    ib_duck_release_data(group->bind);
}

static int32_t aggregate_init(ib_call *call) {
    aggregate_call ctx = {.fn = call->user, .state = call->state};
    ib_duck_invocation inv;
    if (ctx.fn->aggregate_bind && !(ctx.fn = ib_duck_signature(&inv, ctx.fn, call))) return 0;
    if (ctx.fn->aggregate_bind && !bind_group(call, &ctx)) {
        free_group(call->state);
        return 0;
    }
    struct _duckdb_v2_aggregate_function_init_info info = {&ctx};
    ib_duck_error_slot slot = {0};
    error_handle error = ib_duck_begin(&slot);
    ctx.fn->init(&info, &error);
    int32_t ok = ib_duck_finish(call, &error);
    if (!ok && ctx.fn->aggregate_bind) free_group(call->state);
    return ok;
}

static aggregate_call get_group(ib_call *call) {
    aggregate_call ctx = {.fn = call->user, .state = call->state, .count = call->count};
    if (ctx.fn->aggregate_bind) {
        bound_group *group = call->state;
        ctx.state = group->state;
        ctx.bind = group->bind.ptr;
    }
    return ctx;
}

static int32_t aggregate_update(ib_call *call) {
    if (!call->count) return 1;
    aggregate_call ctx = get_group(call);
    ib_duck_invocation inv;
    ctx.fn = ib_duck_signature(&inv, ctx.fn, call);
    if (!ctx.fn) return 0;
    if (ib_duck_null_default(ctx.fn)) return 1;
    if (!ib_duck_input(call, ctx.fn, &ctx.args)) return 0;

    ctx.rows = &ctx.state;
    if (ctx.count > 1) {
        if (ctx.count > SIZE_MAX / sizeof(void *) || !(ctx.rows = malloc(ctx.count * sizeof(void *)))) {
            ib_duck_free_chunk(ctx.args);
            snprintf(call->error, IB_ERROR_SIZE, "cannot allocate aggregate state pointers");
            return 0;
        }
        for (idx_t i = 0; i < ctx.count; i++) ctx.rows[i] = ctx.state;
    }

    struct _duckdb_v2_aggregate_function_update_info info = {&ctx};
    ib_duck_error_slot slot = {0};
    duckdb_v2_error_info_handle error = ib_duck_begin(&slot);
    ctx.fn->update(&info, &error);
    if (ctx.count > 1) free(ctx.rows);
    ib_duck_free_chunk(ctx.args);
    return ib_duck_finish(call, &error);
}

static int32_t aggregate_combine(ib_call *call) {
    // DuckDB's sources getter returns void **, but its contract forbids modifying the source.
    aggregate_call ctx = get_group(call);
    if (ctx.fn->aggregate_bind) {
        const bound_group *source = call->other, *target = call->state;
        if (source->size != target->size) {
            snprintf(call->error, IB_ERROR_SIZE, "DuckDB aggregate state size changed between groups");
            return 0;
        }
        ctx.source = source->state;
    } else ctx.source = (void *)call->other;
    struct _duckdb_v2_aggregate_function_combine_info info = {&ctx};
    ib_duck_error_slot slot = {0};
    duckdb_v2_error_info_handle error = ib_duck_begin(&slot);
    ctx.fn->combine(&info, &error);
    return ib_duck_finish(call, &error);
}

static int32_t aggregate_finalize(ib_call *call) {
    aggregate_call ctx = get_group(call);
    if (!ib_duck_output(call, ctx.fn, &ctx.result)) return 0;
    struct _duckdb_v2_aggregate_function_finalize_info info = {&ctx};
    ib_duck_error_slot slot = {0};
    duckdb_v2_error_info_handle error = ib_duck_begin(&slot);
    ctx.fn->finalize(&info, &error);
    int32_t ok = ib_duck_finish(call, &error) && ib_duck_store(call, ctx.result);
    ib_duck_free_vector(ctx.result);
    return ok;
}

static int32_t aggregate_destroy(ib_call *call) {
    aggregate_call ctx = get_group(call);
    if (ctx.fn->destroy) {
        struct _duckdb_v2_aggregate_function_destroy_info info = {&ctx};
        ib_duck_error_slot slot = {0};
        error_handle error = ib_duck_begin(&slot);
        ctx.fn->destroy(&info, &error);
        // DuckDB ignores errors from state destructors, including during unwinding.
        ib_duck_finish(NULL, &error);
    }
    if (ctx.fn->aggregate_bind) free_group(call->state);
    return 1;
}

DUCKDB_V2_ERROR ib_duck_aggregate_prepare(ib_duck_function *fn, duckdb_v2_error_info_handle *err) {
    if (!fn->size || !fn->init || !fn->update || !fn->combine || !fn->finalize)
        return ib_duck_error(err, "missing required aggregate callback");

    if (fn->aggregate_bind) {
        fn->desc.flags |= IB_CONSTANT_ARGUMENTS;
        fn->desc.state_size = sizeof(bound_group);
    } else {
        aggregate_call ctx = {.fn = fn};
        struct _duckdb_v2_aggregate_function_size_info info = {&ctx};
        ib_duck_error_slot slot = {0};
        duckdb_v2_error_info_handle error = ib_duck_begin(&slot);
        fn->size(&info, &error);
        DUCKDB_V2_ERROR code = ib_duck_propagate(err, &error);
        if (code != DUCKDB_V2_ERROR_NONE) return code;
        if (!ctx.size) return ib_duck_error(err, "aggregate size callback did not set a state size");

        fn->desc.state_size = ctx.size;
    }
    fn->desc.init = aggregate_init;
    fn->desc.update = aggregate_update;
    fn->desc.combine = aggregate_combine;
    fn->desc.finalize = aggregate_finalize;
    fn->desc.destroy = (fn->destroy || fn->aggregate_bind) ? aggregate_destroy : NULL;
    return DUCKDB_V2_ERROR_NONE;
}

void ib_duck_aggregates_api(duckdb_ext_api_v2 *api) {
#define REGISTER_GETTER(phase, name, type, value) \
    api->duckdb_v2_aggregate_function_##phase##_get_##name = phase##_get_##name;
    AGGREGATE_GETTERS(REGISTER_GETTER)
#undef REGISTER_GETTER
    api->duckdb_v2_aggregate_function_bind_set_return_type = bind_set_return_type;
    api->duckdb_v2_aggregate_function_size_set_state_size = size_set_state_size;
    api->duckdb_v2_aggregate_function_update_get_arg_count = update_get_arg_count;
    api->duckdb_v2_aggregate_function_update_get_arg = update_get_arg;
}
