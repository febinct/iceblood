#include <iceblood_extension.h>
#include <stdio.h>
#include <string.h>

/* Keep each result through fetch and let the host borrow its strings. */
typedef struct {
    ib_query_result result;
    uint64_t pos;
} cursor;

static const ib_field fields[] = {{"id", IB_BIGINT}, {"label", IB_VARCHAR}};
static ib_host host;
static int live;

static void release(ib_query_result *r) {
    if (r->release) {
        r->release(r->owner);
        --live;
    }
}

static int32_t query(ib_string sql, ib_query_result *r, char *error) {
    int32_t ok = host.query(host.user, sql.data, sql.size, r, error);
    if (r->release) ++live;
    if (!ok) {
        release(r);
        return 0;
    }
    if (r->schema.count == 2 && r->schema.columns && (!r->count || r->columns)) {
        size_t i = 0;
        for (; i < 2; ++i) {
            const ib_field *f = &r->schema.columns[i];
            if (!f->name || strcmp(f->name, fields[i].name) || f->type != fields[i].type) break;
            if (r->count && (r->columns[i].type != f->type ||
                             !r->columns[i].data || !r->columns[i].valid)) break;
        }
        if (i == 2) return 1;
    }
    release(r);
    strcpy(error, "expected id BIGINT and label VARCHAR");
    return 0;
}

static int32_t init(ib_call *c) {
    cursor *s = c->state;
    if (!c->args[0].valid[0]) {
        strcpy(c->error, "missing SQL");
        return 0;
    }
    return query(*(ib_string *)c->args[0].data, &s->result, c->error);
}

static int32_t fetch(ib_call *c) {
    cursor *s = c->state;
    const ib_vector *in = s->result.columns;
    if (c->count > s->result.count - s->pos) c->count = s->result.count - s->pos;
    for (uint64_t i = 0; i < c->count; ++i, ++s->pos) {
        c->out[0].valid[i] = in[0].valid[s->pos];
        c->out[1].valid[i] = in[1].valid[s->pos];
        if (c->out[0].valid[i]) ((int64_t *)c->out[0].data)[i] = ((int64_t *)in[0].data)[s->pos];
        if (c->out[1].valid[i]) ((ib_string *)c->out[1].data)[i] = ((ib_string *)in[1].data)[s->pos];
    }
    return 1;
}

static int32_t destroy(ib_call *c) {
    cursor *s = c->state;
    release(&s->result);
    return 1;
}

static void shutdown_fixture(void *user) {
    (void)user;
    fprintf(stderr, "host_query close: %d live\n", live);
}

const ib_extension *iceblood_extension_init_host_v1(uint64_t abi, const char *config,
                                                    char error[IB_ERROR_SIZE], const ib_host *api) {
    static const uint64_t args[] = {IB_VARCHAR};
    static ib_table table = {fields, NULL};
    static const ib_function rows = {
        .name = "host_rows", .kind = IB_TABLE, .argc = 1, .args = args, .result = 2, .user = &table,
        .state_size = sizeof(cursor), .init = init, .update = fetch, .destroy = destroy,
    };
    static const ib_extension ext = {
        IB_ABI_V1, sizeof(ib_extension), "host_query", "1", 1, &rows, NULL, shutdown_fixture
    };
    if (abi != IB_ABI_V1 || !api || api->size < sizeof(host) || !api->query) {
        strcpy(error, "missing query host");
        return NULL;
    }
    host = *api;
    /* The byte count, not a NUL, terminates this statement. */
    static const char sql[] = "select 42::bigint as id, upper('ok') as label!";
    ib_string startup = *config ? (ib_string){config, strlen(config)} : (ib_string){sql, sizeof(sql) - 2};
    ib_query_result r = {0};
    if (!query(startup, &r, error)) return NULL;
    int ok = r.count == 1 && r.columns[0].valid[0] && *(int64_t *)r.columns[0].data == 42 &&
             r.columns[1].valid[0] && ((ib_string *)r.columns[1].data)->size == 2 &&
             !memcmp(((ib_string *)r.columns[1].data)->data, "OK", 2);
    release(&r);
    if (!ok) {
        strcpy(error, "wrong result from startup query");
        return NULL;
    }
    return &ext;
}
