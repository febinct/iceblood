#define _POSIX_C_SOURCE 200809L
#include <iceblood_extension.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* Keep each result through fetch and let the host borrow its strings. */
typedef struct {
    ib_query_result result;
    uint64_t pos;
} cursor;

static const ib_field fields[] = {{"id", IB_BIGINT}, {"label", IB_VARCHAR}};
static ib_host host;
static atomic_int live, entered;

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

/* Record the size of each worker's slice. Make the first two calls overlap,
   but bound the wait so a serialization regression reports an error. */
static int32_t batch(ib_call *c) {
    if (++entered == 1) {
        for (int i = 0; i < 2000 && entered < 2; ++i)
            nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
        if (entered < 2) {
            strcpy(c->error, "no concurrent host query");
            return 0;
        }
    }
    char sql[128];
    snprintf(sql, sizeof(sql), "insert into batches values (%llu) returning n as id, 'OK' as label",
             (unsigned long long)c->count);
    ib_query_result r = {0};
    if (!query((ib_string){sql, strlen(sql)}, &r, c->error)) return 0;
    int ok = r.count == 1 && r.columns[0].valid[0] && *(int64_t *)r.columns[0].data == (int64_t)c->count;
    release(&r);
    if (!ok) {
        strcpy(c->error, "incorrect batch size from returning");
        return 0;
    }
    for (uint64_t i = 0; i < c->count; ++i) {
        ((int64_t *)c->out->data)[i] = 1;
        c->out->valid[i] = 1;
    }
    return 1;
}

/* Only post_bind attempts a write. Secret creation must be able to read
   the same session without acquiring permission to change it. */
static int32_t scoped(ib_call *c) {
    const ib_string action = *(const ib_string *)c->args[0].data;
    ib_query_result r = {0};
    const char *reply = NULL;
    if (action.size == 9 && !memcmp(action.data, "post_bind", 9)) {
        const char *sql = "insert into guarded values (8)";
        char msg[IB_ERROR_SIZE] = {0};
        int32_t ok = host.query(host.user, sql, strlen(sql), &r, msg);
        if (r.release) r.release(r.owner);
        if (ok || !strstr(msg, "writes require an executing query")) {
            strcpy(c->error, "planning callback did not run read-only");
            return 0;
        }
        fprintf(stderr, "post_bind read-only\n");
    } else if (action.size == 8 && !memcmp(action.data, "provider", 8)) {
        reply = "demo";
    } else if (action.size == 6 && !memcmp(action.data, "create", 6)) {
        const char *sql = "select n::bigint as id, 'OK' as label from guarded";
        if (!query((ib_string){sql, strlen(sql)}, &r, c->error)) return 0;
        int ok = r.count == 1 && r.columns[0].valid[0] && *(int64_t *)r.columns[0].data == 7;
        release(&r);
        if (!ok) {
            strcpy(c->error, "missing setup snapshot");
            return 0;
        }
        reply = "false";
    }
    *c->out->valid = reply != NULL;
    if (reply) *(ib_string *)c->out->data = (ib_string){reply, strlen(reply)};
    return 1;
}

static int32_t probe(ib_call *c) {
    for (uint64_t i = 0; i < c->count; ++i) {
        ib_string sql = ((const ib_string *)c->args[0].data)[i];
        if (sql.size) {
            ib_query_result r = {0};
            if (!query(sql, &r, c->error)) return 0;
            ((int64_t *)c->out->data)[i] = r.count;
            release(&r);
        } else {
            ((int64_t *)c->out->data)[i] = 0;
        }
        c->out->valid[i] = 1;
    }
    return 1;
}

static void shutdown_fixture(void *user) {
    (void)user;
    fprintf(stderr, "host_query close: %d live\n", atomic_load(&live));
}

const ib_extension *iceblood_extension_init_host_v1(uint64_t abi, const char *config,
                                                    char error[IB_ERROR_SIZE], const ib_host *api) {
    static const uint64_t args[] = {IB_VARCHAR};
    static ib_table table = {fields, NULL};
    static const ib_function functions[] = {
        {.name = "host_rows", .kind = IB_TABLE, .argc = 1, .args = args, .result = 2, .user = &table,
         .state_size = sizeof(cursor), .init = init, .update = fetch, .destroy = destroy},
        {.name = "host_batch", .kind = IB_SCALAR, .result = IB_BIGINT,
         .flags = IB_PARALLEL | IB_VOLATILE, .scalar = batch},
    };
    static const ib_extension ext = {
        IB_ABI_V1, sizeof(ib_extension), "host_query", "1", 2, functions, NULL, shutdown_fixture
    };
    if (abi != IB_ABI_V1 || !api || api->size < sizeof(host) || !api->query) {
        strcpy(error, "missing query host");
        return NULL;
    }
    host = *api;
    if (!strcmp(config, "probe")) {
        static const ib_function function = {
            .name = "host_probe", .kind = IB_SCALAR, .argc = 1, .args = args, .result = IB_BIGINT, .scalar = probe,
        };
        static const ib_extension dependency = {
            IB_ABI_V1, sizeof(ib_extension), "host_probe", "1", 1, &function, NULL, NULL
        };
        return &dependency;
    }
    if (!strcmp(config, "scopes")) {
        static const uint64_t triple[] = {IB_VARCHAR, IB_VARCHAR, IB_VARCHAR};
        static const ib_function hooks[] = {
            {.name = "secret", .kind = IB_HOOK, .argc = 3, .args = triple, .result = IB_VARCHAR, .scalar = scoped},
            {.name = "planning", .kind = IB_HOOK, .argc = 3, .args = triple, .result = IB_VARCHAR, .scalar = scoped},
        };
        static const ib_extension scoped_ext = {
            IB_ABI_V1, sizeof(ib_extension), "host_query", "1", 2, hooks, NULL, shutdown_fixture
        };
        return &scoped_ext;
    }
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
