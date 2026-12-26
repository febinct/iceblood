#define _POSIX_C_SOURCE 200809L
#include <iceblood_extension.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* One native int64, one byte of length (255 for NULL), then the label bytes. */
enum { BATCH = 127, MISSING = 255 };
typedef struct {
    FILE *file;
    char *target;
    int finished, calls;
} cursor;
static enum { NORMAL, OPTIONS, OPEN, UPDATE, FINISH, EXCESS, INVALID, SLOW } mode;
static int live, opened, updated, finalized, destroyed;

static int32_t fail(ib_call *c, const char *message) {
    strcpy(c->error, message);
    return 0;
}

static void release(void *owner) {
    free(owner);
    --live;
}

/* Every callback requires release, including errors, EOF and destroy. */
static void *own(ib_call *c, size_t bytes) {
    ++live;
    c->release = release;
    return c->owner = malloc(bytes);
}

static int options(const ib_copy *p) {
    if (mode != OPTIONS) return p->option_count == 0;
    const ib_field expected[] = {
        {"active", IB_BOOL}, {"bias", IB_INTEGER}, {"buffer_size", IB_BIGINT},
        {"flag", IB_BOOL}, {"skip", IB_VARCHAR}, {"tag", IB_VARCHAR}
    };
    if (p->option_count != sizeof expected / sizeof *expected || !p->options || !p->values) return 0;
    for (uint64_t i = 0; i < p->option_count; ++i) {
        const ib_vector *v = p->values + i;
        if (strcmp(p->options[i].name, expected[i].name) || p->options[i].type != expected[i].type ||
            v->type != expected[i].type || !v->valid[0] || !v->data) return 0;
    }
    ib_string skip = *(ib_string *)p->values[4].data;
    ib_string tag = *(ib_string *)p->values[5].data;
    return *(int64_t *)p->values[0].data == 0 && *(int64_t *)p->values[1].data == 7 &&
           *(int64_t *)p->values[2].data == INT64_C(4294967296) && *(int64_t *)p->values[3].data == 1 &&
           skip.size == 1 && skip.data[0] == '8' &&
           tag.size == 5 && !memcmp(tag.data, "café", 5);
}

static int32_t init(ib_call *c) {
    ++opened;
    cursor *s = c->state;
    const ib_copy *p = c->other;
    if (!s || (uintptr_t)s % 16 || s->file || s->target || s->calls || s->finished ||
        c->user != &live || !p || !p->path || p->from > 1) return fail(c, "bad copy init");
    if (!own(c, 1)) return fail(c, "allocation failed");
    const ib_field *f = p->schema.columns;
    if (p->schema.count != 2 || !f || strcmp(f[0].name, "id") || f[0].type != IB_BIGINT ||
        strcmp(f[1].name, "label") || f[1].type != IB_VARCHAR) return fail(c, "bad copy schema");
    if (!options(p)) return fail(c, "bad copy options");
    if (mode == OPEN) return fail(c, "copy open rejected");
    if (!p->from && !(s->target = strdup(p->path))) return fail(c, "allocation failed");
    s->file = fopen(p->path, p->from ? "rb" : "wbx");
    if (!s->file) {
        free(s->target);
        return fail(c, "copy file open failed");
    }
    ++live;
    return 1;
}

static int32_t write_rows(ib_call *c, FILE *file) {
    const ib_vector *v = c->args;
    if (c->argc != 2 || !v || v[0].type != IB_BIGINT || v[1].type != IB_VARCHAR)
        return fail(c, "bad copy inputs");
    for (uint64_t i = 0; i < c->count; ++i) {
        ib_string label = v[1].valid[i] ? ((ib_string *)v[1].data)[i] : (ib_string){0};
        if (!v[0].valid[i] || label.size >= MISSING) return fail(c, "invalid copy row");
        if (!fwrite((int64_t *)v[0].data + i, sizeof(int64_t), 1, file) ||
            fputc(v[1].valid[i] ? (int)label.size : MISSING, file) == EOF ||
            (label.size && !fwrite(label.data, label.size, 1, file))) return fail(c, "copy write failed");
    }
    return 1;
}

static int32_t read_rows(ib_call *c, FILE *file) {
    ib_vector *v = c->out;
    if (c->argc || !v || v[0].type != IB_BIGINT || v[1].type != IB_VARCHAR)
        return fail(c, "bad copy outputs");
    if (mode == EXCESS) { ++c->count; return 1; }
    uint64_t i = 0;
    while (i < c->count && i < BATCH) {
        size_t n = fread((int64_t *)v[0].data + i, 1, sizeof(int64_t), file);
        if (!n && feof(file)) break;
        int size = fgetc(file);
        if (n != sizeof(int64_t) || size == EOF) return fail(c, "truncated copy row");
        v[0].valid[i] = mode == INVALID ? 2 : 1;
        v[1].valid[i] = size != MISSING;
        if (size != MISSING) {
            char *data = (char *)c->owner + MISSING * i;
            if (size && !fread(data, size, 1, file)) return fail(c, "truncated copy label");
            ((ib_string *)v[1].data)[i] = (ib_string){data, (uint64_t)size};
        }
        ++i;
    }
    c->count = i;
    return 1;
}

static int32_t update(ib_call *c) {
    ++updated;
    cursor *s = c->state;
    if (!s || !s->file || s->finished || c->user != &live || c->other || !c->count)
        return fail(c, "bad copy update");
    if (!own(c, s->target ? 1 : BATCH * MISSING)) return fail(c, "allocation failed");
    ++s->calls;
    if (mode == UPDATE && s->calls == 2) return fail(c, "second copy update rejected");
    if (mode == SLOW) {
        if (s->calls == 1) { fputs("reading copy rows\n", stderr); fflush(stderr); }
        nanosleep(&(struct timespec){0, 20000000}, NULL);
    }
    return s->target ? write_rows(c, s->file) : read_rows(c, s->file);
}

static int32_t finalize(ib_call *c) {
    ++finalized;
    cursor *s = c->state;
    if (!s || !s->file || c->user != &live || c->other) return fail(c, "bad copy finalize");
    if (!own(c, 1)) return fail(c, "allocation failed");
    if (mode == FINISH) return fail(c, "copy finalize rejected");
    int rc = fclose(s->file);
    s->file = NULL;
    if (rc) return fail(c, "copy close failed");
    s->finished = 1;
    return 1;
}

static int32_t destroy(ib_call *c) {
    ++destroyed;
    cursor *s = c->state;
    if (s->file) fclose(s->file);
    if (s->target && !s->finished) remove(s->target);
    free(s->target);
    if (c->user == &live && !c->other) --live;
    return own(c, 1) != NULL;
}

static void close_copy(void *user) {
    fprintf(stderr, "copy close: %d live, %d open, %d update, %d finalize, %d destroy\n",
            user == &live ? live : -1, opened, updated, finalized, destroyed);
}

const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]) {
    static ib_function f = {
        .name = "native_records", .kind = IB_COPY, .user = &live, .state_size = sizeof(cursor),
        .init = init, .update = update, .finalize = finalize, .destroy = destroy
    };
    static ib_extension ext = {IB_ABI_V1, sizeof(ib_extension), "native_copy", "1", 1, &f, &live, close_copy};
    if (abi != IB_ABI_V1 || !config) return NULL;
    if (!*config) return &ext;
    if (!strcmp(config, "options")) mode = OPTIONS;
    else if (!strcmp(config, "open")) mode = OPEN;
    else if (!strcmp(config, "update")) mode = UPDATE;
    else if (!strcmp(config, "finish")) mode = FINISH;
    else if (!strcmp(config, "excess")) mode = EXCESS;
    else if (!strcmp(config, "invalid")) mode = INVALID;
    else if (!strcmp(config, "slow")) mode = SLOW;
    else if (!strcmp(config, "flags")) f.flags = IB_VOLATILE;
    else if (!strcmp(config, "missing")) f.finalize = NULL;
    else { strcpy(error, "unknown copy config"); return NULL; }
    return &ext;
}
