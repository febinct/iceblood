#include <iceblood_extension.h>
#include <string.h>
#include <stdlib.h>

static int32_t reject(ib_call *c, const char *message) {
    strcpy(c->error, message);
    return 0;
}

static void put(ib_vector *v, uint64_t i, int64_t x) {
    v->valid[i] = 1;
    ((int64_t *)v->data)[i] = x;
}

static int64_t tag(const ib_vector *v, uint64_t i) {
    return v->valid[i] ? (int64_t)v->type : -(int64_t)v->type;
}

/* The module owns type 0. These inputs use a local BIGINT[] at 1 and an
   optional struct at 2 that refers to it. The field name includes a space. */
static int check_types(ib_call *c) {
    const ib_call_with_types *frame = (const ib_call_with_types *)c;
    uint64_t n = 0;
    for (uint64_t i = 0; i < c->argc; ++i) {
        uint64_t type = c->args[i].type;
        if (type >= IB_NESTED(1) && type - IB_NESTED(0) > n) n = type - IB_NESTED(0);
    }
    if (frame->type_count != n) return 0;
    if (!n) return frame->types == NULL;
    const ib_nested_type *types = frame->types;
    if (!types || types[0].kind != IB_LIST || types[0].count != 1 ||
        types[0].fields[0].type != IB_BIGINT) return 0;
    return n == 1 || (n == 2 && types[1].kind == IB_STRUCT && types[1].count == 1 &&
                      types[1].fields[0].type == IB_NESTED(1) &&
                      !strcmp(types[1].fields[0].name, "a b"));
}

static int32_t scalar(ib_call *c) {
    if (!check_types(c)) return reject(c, "bad scalar shape table");
    const ib_vector *arg = c->args;
    for (uint64_t i = 0; i < c->count; ++i) put(c->out, i, tag(arg, i));
    return 1;
}

static int32_t exact(ib_call *c) {
    for (uint64_t i = 0; i < c->count; ++i) put(c->out, i, 100);
    return 1;
}

/* Read all three slot layouts and the scalar literal mask together. */
static int32_t payload(ib_call *c) {
    const ib_vector *v = c->args;
    if (v[0].type != IB_INTEGER || v[1].type != IB_DECIMAL(38, 3) ||
        v[2].type != IB_VARCHAR || !c->other || *(const uint64_t *)c->other != 6)
        return reject(c, "bad payload signature or constants");
    for (uint64_t i = 0; i < c->count; ++i) {
        ib_wide d = ((ib_wide *)v[1].data)[i];
        ib_string s = ((ib_string *)v[2].data)[i];
        if (d.hi != UINT64_MAX || d.lo != (uint64_t)-1234 ||
            s.size != 3 || memcmp(s.data, "abc", 3))
            return reject(c, "bad payload value");
        put(c->out, i, ((int64_t *)v[0].data)[i]);
    }
    return 1;
}

typedef struct { uint64_t type, rows; } total;

static int32_t init(ib_call *c) {
    if (c->count || c->argc != 1 || !c->args || c->args[0].type == IB_ANY)
        return reject(c, "expected concrete empty input");
    if (!check_types(c)) return reject(c, "bad aggregate init shape table");
    ((total *)c->state)->type = c->args[0].type;
    return 1;
}

static int32_t update(ib_call *c) {
    total *state = c->state;
    if (!check_types(c)) return reject(c, "bad aggregate update shape table");
    if (state->type != c->args[0].type) return reject(c, "type changed at update");
    state->rows += c->count;
    return 1;
}

static int32_t combine(ib_call *c) {
    total *state = c->state;
    const total *other = c->other;
    if (state->type != other->type) return reject(c, "type changed at combine");
    state->rows += other->rows;
    return 1;
}

static int32_t finish(ib_call *c) {
    total *state = c->state;
    put(c->out, 0, (int64_t)(state->rows * 1000000 + state->type));
    return 1;
}

static ib_field fields[] = {{"arg", IB_BIGINT}, {"opt", IB_BIGINT}, {"present", IB_BIGINT}};
static ib_table fixed = {fields, NULL};
static const char *names[] = {"item", "extra"};
static ib_dynamic_table dynamic = {1, names, NULL, 2};
static int option;
static ib_table_with_options options = {{1, names, &option, 2}, 2};
typedef struct { int64_t first, second, mask; int done; } cursor;

static int32_t open_fixed(ib_call *c) {
    if (!check_types(c)) return reject(c, "bad table shape table");
    cursor *s = c->state;
    s->first = tag(c->args, 0);
    return 1;
}

static int32_t bind_table(ib_call *c) {
    if (c->count != 1 || c->argc != 2 || !c->other ||
        c->args[0].type == IB_ANY || c->args[1].type == IB_ANY)
        return reject(c, "invalid bound arguments");
    if (!check_types(c)) return reject(c, "bad dynamic shape table");
    ib_table_schema *schema = (ib_table_schema *)c->out;
    schema->count = 3;
    schema->columns = fields;
    if (c->state) {
        cursor *s = c->state;
        s->first = tag(c->args, 0);
        s->second = tag(c->args + 1, 0);
        s->mask = *(const uint64_t *)c->other + (c->user == &option ? 100 : 0);
    }
    return 1;
}

static int32_t fetch(ib_call *c) {
    cursor *s = c->state;
    if (s->done) { c->count = 0; return 1; }
    put(c->out, 0, s->first);
    if (s->mask) {
        put(c->out + 1, 0, s->second);
        put(c->out + 2, 0, s->mask);
    }
    c->count = s->done = 1;
    return 1;
}

static int32_t destroy(ib_call *c) { return c->state != NULL; }

static const uint64_t any[] = {IB_ANY, IB_ANY, IB_ANY};
static ib_field child = {NULL, IB_INTEGER};
static const ib_nested_type shape = {IB_LIST, 1, &child};
#define OPTIONS(name_, a, b, table_) { .name=name_, .kind=IB_TABLE, .argc=2, \
    .args=(const uint64_t[]){a, b}, .flags=IB_DYNAMIC_SCHEMA | IB_TYPED_OPTIONS, \
    .user=table_, .scalar=bind_table, .state_size=sizeof(cursor), .init=bind_table, \
    .update=fetch, .destroy=destroy }
static ib_table_with_options wildcard = {{1, names, NULL, 2}, 2};
/* Return the first argument's type or, for a different literal mode,
   a schema-local BIGINT[] independent of the registered INTEGER[]. */
static int32_t resolve(ib_call *c) {
    static const ib_field element = {NULL, IB_BIGINT};
    static const ib_nested_type list = {IB_LIST, 1, &element};
    if (c->count != 1 || c->state || !c->other || !c->out || !check_types(c))
        return reject(c, "bad resolver frame");
    uint64_t mask = *(const uint64_t *)c->other;
    int64_t mode = 1;
    if (c->argc) {
        if (!(mask & 2) || !c->args[1].valid[0]) return reject(c, "mode must be constant");
        if (!(mask & 1) && c->args[0].valid[0]) return reject(c, "expected placeholder");
        mode = *(int64_t *)c->args[1].data;
        if (mode == 6 && (mask != 3 || c->args[0].valid[0])) return reject(c, "expected literal NULL");
    }
    ib_table_schema *schema = (ib_table_schema *)c->out;
    ib_field *field = malloc(sizeof(*field));
    if (!field) return reject(c, "allocation failed");
    c->owner = field;
    c->release = free;
    if (mode == 4) return reject(c, "failed to resolve");
    field->name = "result";
    field->type = mode == 5 ? IB_ANY : mode == 1 || mode == 3 ? IB_NESTED(0) : c->args[0].type;
    schema->columns = field;
    schema->count = mode == 7 ? 0 : 1;
    if (field->type >= IB_NESTED(0)) {
        if (field->type == IB_NESTED(1)) field->type = IB_NESTED(0);
        else if (mode == 0) { schema->types = &shape; schema->type_count = 1; return 1; }
        schema->types = &list;
        schema->type_count = 1;
    }
    return 1;
}

static int32_t resolved(ib_call *c) {
    static const char packed[] = {1,0,0,0, 1, 42,0,0,0,0,0,0,0};
    const ib_call_with_types *frame = (const ib_call_with_types *)c;
    if (c->state || !c->other) return reject(c, "bad bound frame");
    int64_t mode = c->argc ? *(int64_t *)c->args[1].data : 1;
    if (mode == 2) { c->out->type = IB_ANY; return 1; }
    if (mode == 1 || mode == 3) {
        if (c->out->type != IB_NESTED(1) || frame->type_count != 1 ||
            frame->types[0].kind != IB_LIST || frame->types[0].fields[0].type != IB_BIGINT)
            return reject(c, "bad bound list type");
        for (uint64_t i = 0; i < c->count; ++i) {
            c->out->valid[i] = 1;
            ((ib_string *)c->out->data)[i] = (ib_string){packed, mode == 3 ? 1 : sizeof(packed)};
        }
        return 1;
    }
    const ib_vector *v = c->args;
    if (c->out->type != v->type || !check_types(c)) return reject(c, "bad bound result tag");
    size_t width = v->type >= IB_NESTED(0) || v->type == IB_VARCHAR ? sizeof(ib_string) : sizeof(int64_t);
    memcpy(c->out->data, v->data, c->count * width);
    memcpy(c->out->valid, v->valid, c->count);
    return 1;
}

#define RESOLVER_FLAGS (IB_RESOLVE_SCALAR | IB_CONSTANT_ARGUMENTS | IB_PARALLEL | IB_CALLED_ON_NULL)
static ib_function functions[] = {
    {.name="any_tag", .kind=IB_SCALAR, .args=any, .argc=1, .result=IB_BIGINT,
     .flags=IB_CALLED_ON_NULL | IB_PARALLEL, .scalar=scalar},
    {.name="any_pick", .flags=IB_CALLED_ON_NULL, .kind=IB_SCALAR, .args=any, .argc=1, .result=IB_BIGINT, .scalar=scalar},
    {.name="any_pick", .flags=IB_CALLED_ON_NULL, .kind=IB_SCALAR, .args=(const uint64_t[]){IB_BIGINT}, .argc=1,
     .result=IB_BIGINT, .scalar=exact},
    {.name="any_payload", .kind=IB_SCALAR, .args=any, .argc=3, .result=IB_BIGINT,
     .flags=IB_PARALLEL | IB_CONSTANT_ARGUMENTS, .scalar=payload},
    {.name="any_choose", .kind=IB_SCALAR, .args=(const uint64_t[]){IB_ANY, IB_INTEGER}, .argc=2,
     .flags=RESOLVER_FLAGS, .result=IB_ANY, .init=resolve, .scalar=resolved},
    {.name="any_nullary", .kind=IB_SCALAR, .flags=RESOLVER_FLAGS,
     .result=IB_ANY, .init=resolve, .scalar=resolved},
    {.name="any_total", .kind=IB_AGGREGATE, .args=any, .argc=1, .result=IB_BIGINT,
     .flags=IB_PARALLEL, .state_size=sizeof(total), .init=init, .update=update,
     .combine=combine, .finalize=finish},
    OPTIONS("any_opts", IB_BIGINT, IB_ANY, &wildcard),
    OPTIONS("any_opts", IB_ANY, IB_BIGINT, &options),
    {.name="any_row", .kind=IB_TABLE, .args=any, .argc=1, .result=1, .user=&fixed,
     .state_size=sizeof(cursor), .init=open_fixed, .update=fetch, .destroy=destroy},
    {.name="any_bind", .kind=IB_TABLE, .args=any, .argc=2, .flags=IB_DYNAMIC_SCHEMA,
     .user=&dynamic, .scalar=bind_table, .state_size=sizeof(cursor), .init=bind_table,
     .update=fetch, .destroy=destroy},
};

const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]) {
    static const ib_extension_with_types ext = {
        {IB_ABI_V1, sizeof(ext), "any", "1", sizeof functions / sizeof *functions, functions, NULL, NULL},
        1, &shape
    };
    if (abi != IB_ABI_V1) return NULL;
    if (!strcmp(config, "result")) functions[0].result = IB_ANY;
    else if (!strcmp(config, "column")) fields[0].type = IB_ANY;
    else if (!strcmp(config, "child")) child.type = IB_ANY;
    else if (!strcmp(config, "duplicate")) functions[2].args = any;
    else if (!strcmp(config, "no_resolve")) functions[4].init = NULL;
    else if (!strcmp(config, "fixed_resolve")) functions[4].result = IB_INTEGER;
    else if (!strcmp(config, "agg_resolve")) functions[6].flags |= IB_RESOLVE_SCALAR;
    else if (!strcmp(config, "table_resolve")) functions[7].flags |= IB_RESOLVE_SCALAR;
    else if (*config) { strcpy(error, "unknown any config"); return NULL; }
    return &ext.base;
}
