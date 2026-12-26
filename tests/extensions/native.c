#include <iceblood_extension.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static atomic_int live;
static atomic_llong serial;
static int64_t delta = 2;

static int32_t fail(ib_call *c, const char *message) {
    strcpy(c->error, message);
    return 0;
}

static void release(void *ptr) {
    free(ptr);
    --live;
}

static int32_t shift(ib_call *c) {
    if (c->user != &delta || c->argc != 1) return fail(c, "missing function data");
    ++live;
    c->owner = malloc(1);
    c->release = release;
    for (uint64_t i = 0; i < c->count; ++i) {
        int64_t x = c->args[0].valid[i] ? ((int64_t *)c->args[0].data)[i] : 40;
        if (x == -123) return fail(c, "scalar rejected -123");
        ((int64_t *)c->out->data)[i] = x + *(int64_t *)c->user;
        c->out->valid[i] = x != 3;
    }
    return 1;
}

static int32_t subtract(ib_call *c) {
    for (uint64_t i = 0; i < c->count; ++i) {
        if (!c->args[0].valid[i] || !c->args[1].valid[i]) return fail(c, "unexpected NULL");
        ((int64_t *)c->out->data)[i] = ((int64_t *)c->args[0].data)[i] - ((int64_t *)c->args[1].data)[i];
        c->out->valid[i] = 1;
    }
    return 1;
}

static int32_t malformed(ib_call *c) {
    ++live;
    c->owner = malloc(1);
    c->release = release;
    c->out->valid[0] = 1;
    switch (c->out->type) {
    case IB_VARCHAR: *(ib_string *)c->out->data = (ib_string){"\xff", 1}; break;
    case IB_INTEGER: *(int64_t *)c->out->data = INT64_MAX; break;
    case IB_BOOL: *(int64_t *)c->out->data = 2; break;
    default: c->out->valid[0] = 2;
    }
    return 1;
}

static int32_t next(ib_call *c) {
    for (uint64_t i = 0; i < c->count; ++i) {
        ((int64_t *)c->out->data)[i] = ++serial;
        c->out->valid[i] = 1;
    }
    return 1;
}

typedef struct { int64_t sum, seen; } total;

static int32_t init(ib_call *c) {
    total *t = c->state;
    if ((uintptr_t)t % 16 || t->sum || t->seen) return fail(c, "invalid initial state");
    ++live;
    return 1;
}

static int32_t update(ib_call *c) {
    total *t = c->state;
    for (uint64_t i = 0; i < c->count; ++i) {
        int64_t x = ((int64_t *)c->args[0].data)[i];
        if (!c->args[0].valid[i]) return fail(c, "unexpected NULL");
        if (x == -123) return fail(c, "aggregate rejected -123");
        t->sum += x;
        t->seen = 1;
    }
    return 1;
}

static int32_t combine(ib_call *c) {
    total *target = c->state;
    const total *source = c->other;
    target->sum += source->sum;
    target->seen |= source->seen;
    return 1;
}

static int32_t finalize(ib_call *c) {
    total *t = c->state;
    *(int64_t *)c->out->data = t->sum;
    c->out->valid[0] = t->seen || c->user == &live;
    return 1;
}

static int32_t destroy(ib_call *c) {
    (void)c;
    --live;
    return 1;
}

static void finish(void *user) {
    fprintf(stderr, "native close: %d live\n", user == &live ? atomic_load(&live) : -1);
}

static const uint64_t args[] = {IB_BIGINT, IB_BIGINT};
static const uint64_t small[] = {IB_INTEGER, IB_INTEGER};
static ib_function functions[] = {
    {.name = "native_shift", .kind = IB_SCALAR, .argc = 1, .args = args, .result = IB_BIGINT,
     .flags = IB_CALLED_ON_NULL, .user = &delta, .scalar = shift},
    {.name = "native_total", .kind = IB_AGGREGATE, .argc = 1, .args = args, .result = IB_BIGINT,
     .state_size = sizeof(total), .init = init, .update = update, .combine = combine,
     .finalize = finalize, .destroy = destroy},
    {.name = "native_sub", .kind = IB_SCALAR, .argc = 2, .args = args, .result = IB_BIGINT, .scalar = subtract},
    {.name = "native_next", .kind = IB_SCALAR, .result = IB_BIGINT, .flags = IB_VOLATILE, .scalar = next},
};

const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]) {
    static ib_extension ext = {
        IB_ABI_V1, sizeof(ib_extension), "native", "1", sizeof functions / sizeof *functions,
        functions, &live, finish
    };
    if (abi != IB_ABI_V1 || !config) return NULL;
    fputs("native init\n", stderr);
    if (!*config) return &ext;
    if (!strcmp(config, "abi")) ext.abi++;
    else if (!strcmp(config, "size")) ext.size--;
    else if (!strcmp(config, "badtype")) functions[0].result = 999;
    else if (!strcmp(config, "scalar")) functions[0].scalar = NULL;
    else if (!strcmp(config, "combine")) functions[1].combine = NULL;
    else if (!strcmp(config, "duck")) functions[0].name = "duck_shift";
    else if (!strcmp(config, "empty-zero")) functions[1].user = &live;
    else if (!strcmp(config, "collision")) functions[1] = functions[0];
    else if (!strcmp(config, "overload")) {
        functions[3] = functions[2];
        functions[3].args = small;
        functions[3].result = IB_INTEGER;
    } else if (!strcmp(config, "builtin")) functions[0].name = "abs";
    else if (!strncmp(config, "malformed-", 10)) {
        functions[0].scalar = malformed;
        if (!strcmp(config, "malformed-text")) functions[0].result = IB_VARCHAR;
        if (!strcmp(config, "malformed-int")) functions[0].result = IB_INTEGER;
        if (!strcmp(config, "malformed-bool")) functions[0].result = IB_BOOL;
    } else {
        strcpy(error, "unknown native config");
        return NULL;
    }
    return &ext;
}
