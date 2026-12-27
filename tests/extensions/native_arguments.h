/* Included by native.c. Exercise argument binding without a compatibility adapter. */
static const char *const sum_names[] = {"x", NULL, "factor"};
static const char *const total_names[] = {"x", "factor"};
static ib_table_with_options sum_options = {{2, sum_names, &live, 4}, 0};
static ib_wide_parameters wide_options = {{{2, sum_names, &live, 4}, 0}, NULL, 0};
static ib_table_with_options total_options = {{1, total_names, &live, 2}, 0};

static int32_t argument_sum(ib_call *c) {
    uint64_t present = ((ib_call_with_types *)c)->present;
    if (c->argc < 2 || c->user != &live || !c->other) return fail(c, "invalid scalar frame");
    uint64_t last = c->argc - 1;
    int supplied;
    if (last < 64) {
        uint64_t option = UINT64_C(1) << last;
        if ((present & (option - 1)) != option - 1) return fail(c, "missing positional values");
        if (!(*(const uint64_t *)c->other & option)) return fail(c, "missing constant factor");
        supplied = (present & option) != 0;
    } else {
        const uint8_t *tail = ((ib_call_with_arguments *)c)->tail;
        if (present != UINT64_MAX || !tail) return fail(c, "missing wide parameters");
        for (uint64_t j = 64; j < last; ++j)
            if (!(tail[j - 64] & IB_SUPPLIED)) return fail(c, "missing variadic argument");
        if (!(tail[last - 64] & IB_LITERAL)) return fail(c, "missing wide constant factor");
        supplied = tail[last - 64] & IB_SUPPLIED;
    }
    for (uint64_t i = 0; i < c->count; ++i) {
        int64_t sum = 0;
        for (uint64_t j = 0; j < last; ++j) sum += ((int64_t *)c->args[j].data)[i];
        int64_t factor = supplied ? ((int64_t *)c->args[last].data)[i] : 2;
        ((int64_t *)c->out->data)[i] = sum * factor;
        c->out->valid[i] = 1;
    }
    return 1;
}

typedef struct { int64_t sum, factor; uint64_t present; } argument_state;

static int32_t argument_init(ib_call *c) {
    argument_state *s = c->state;
    if (c->user != &live || c->argc != 2 || c->count != 1 || !c->other || c->args[0].valid[0])
        return fail(c, "invalid aggregate bind row");
    s->present = ((ib_call_with_types *)c)->present;
    if ((*(const uint64_t *)c->other & 3) != 2) return fail(c, "expected constant factor");
    s->factor = s->present & 2 ? *(int64_t *)c->args[1].data : 2;
    ++live;
    return 1;
}

static int32_t argument_update(ib_call *c) {
    argument_state *s = c->state;
    if (c->user != &live || c->argc != 2 || c->other || ((ib_call_with_types *)c)->present != s->present)
        return fail(c, "invalid aggregate update");
    for (uint64_t i = 0; i < c->count; ++i) s->sum += ((int64_t *)c->args[0].data)[i] * s->factor;
    return 1;
}

static int32_t argument_combine(ib_call *c) {
    const argument_state *src = c->other;
    argument_state *dst = c->state;
    if (c->user != &live || !src || src->factor != dst->factor) return fail(c, "inconsistent aggregate bind");
    dst->sum += src->sum;
    return 1;
}

static int32_t argument_final(ib_call *c) {
    if (c->user != &live || c->other) return fail(c, "invalid aggregate finalize");
    *(int64_t *)c->out->data = ((argument_state *)c->state)->sum;
    c->out->valid[0] = 1;
    return 1;
}

static const ib_extension *argument_fixture(void) {
    static const uint64_t types[] = {IB_BIGINT, IB_BIGINT, IB_BIGINT};
    static const ib_function defs[] = {
        {.name = "arg_sum", .kind = IB_SCALAR, .argc = 3, .args = types, .result = IB_BIGINT,
         .flags = IB_PARAMETERS | IB_VARIADIC | IB_CONSTANT_ARGUMENTS | IB_PARALLEL,
         .user = &sum_options, .scalar = argument_sum},
        {.name = "arg_wide", .kind = IB_SCALAR, .argc = 3, .args = types, .result = IB_BIGINT,
         .flags = IB_PARAMETERS | IB_VARIADIC | IB_CONSTANT_ARGUMENTS | IB_PARALLEL | IB_WIDE_ARGS,
         .user = &wide_options, .scalar = argument_sum},
        {.name = "arg_total", .kind = IB_AGGREGATE, .argc = 2, .args = types, .result = IB_BIGINT,
         .flags = IB_PARAMETERS | IB_CONSTANT_ARGUMENTS | IB_PARALLEL, .user = &total_options,
         .state_size = sizeof(argument_state), .init = argument_init, .update = argument_update,
         .combine = argument_combine, .finalize = argument_final, .destroy = destroy},
    };
    static const ib_extension ext = {IB_ABI_V1, sizeof(ib_extension), "native", "1", 3, defs, &live, finish};
    return &ext;
}
