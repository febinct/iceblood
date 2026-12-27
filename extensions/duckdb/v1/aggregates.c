#include "bridge.h"

static int32_t aggregate_init(ib_call *call) {
    ib_duck_function *fn = call->user;
    struct _duckdb_function_info info = {fn};
    ib_duck_scope previous = ib_duck_enter(call->error, fn->config);
    fn->init(&info, call->state);
    return ib_duck_leave(previous);
}

static int32_t aggregate_update(ib_call *call) {
    ib_duck_function *fn = call->user;
    struct _duckdb_function_info info = {fn};
    ib_duck_scope previous = ib_duck_enter(call->error, fn->config);
    // Iceblood sends one group per call. DuckDB expects one state pointer per row.
    duckdb_aggregate_state states[IB_DUCK_VECTOR_SIZE];
    for (idx_t offset = 0; offset < call->count;) {
        idx_t count = call->count - offset;
        if (count > IB_DUCK_VECTOR_SIZE) count = IB_DUCK_VECTOR_SIZE;
        duckdb_data_chunk chunk;
        if (!ib_duck_input_slice(call, offset, count, &chunk)) {
            ib_duck_leave(previous);
            return 0;
        }
        for (idx_t i = 0; i < count; i++) states[i] = call->state;
        fn->update(&info, chunk, states);
        ib_duck_free_chunk(chunk);
        if (ib_duck_failed()) break;
        offset += count;
    }
    return ib_duck_leave(previous);
}

static int32_t aggregate_combine(ib_call *call) {
    ib_duck_function *fn = call->user;
    struct _duckdb_function_info info = {fn};
    duckdb_aggregate_state source = (duckdb_aggregate_state)call->other;
    duckdb_aggregate_state target = call->state;
    ib_duck_scope previous = ib_duck_enter(call->error, fn->config);
    fn->combine(&info, &source, &target, 1);
    return ib_duck_leave(previous);
}

static int32_t aggregate_finalize(ib_call *call) {
    ib_duck_function *fn = call->user;
    struct _duckdb_function_info info = {fn};
    duckdb_aggregate_state state = call->state;
    duckdb_vector out;
    ib_duck_scope previous = ib_duck_enter(call->error, fn->config);
    int32_t ok = ib_duck_output(call, 1, &out);
    if (ok) {
        fn->finalize(&info, &state, out, 1, 0);
        ok = !ib_duck_failed() && ib_duck_store_slice(call, 0, 1, out);
        ib_duck_free_vector(out);
    }
    return ib_duck_leave(previous) && ok;
}

static int32_t aggregate_destroy(ib_call *call) {
    ib_duck_function *fn = call->user;
    duckdb_aggregate_state state = call->state;
    ib_duck_scope previous = ib_duck_enter(call->error, fn->config);
    fn->destroy(&state, 1);
    return ib_duck_leave(previous);
}

int32_t ib_duck_aggregate_prepare(ib_duck_function *fn) {
    if (!fn->size || !fn->init || !fn->update || !fn->combine || !fn->finalize) {
        ib_duck_error("missing required aggregate callback");
        return 0;
    }
    // The descriptor fixes the state size for the lifetime of the registration.
    struct _duckdb_function_info info = {fn};
    idx_t size = fn->size(&info);
    if (ib_duck_failed()) return 0;
    if (!size || size > PTRDIFF_MAX) {
        ib_duck_error("invalid aggregate state size");
        return 0;
    }
    fn->desc.state_size = size;
    fn->desc.init = aggregate_init;
    fn->desc.update = aggregate_update;
    fn->desc.combine = aggregate_combine;
    fn->desc.finalize = aggregate_finalize;
    fn->desc.destroy = fn->destroy ? aggregate_destroy : NULL;
    return 1;
}
