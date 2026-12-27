#define _POSIX_C_SOURCE 200809L
#include "arrow.h"
#include "types.h"
#include "vectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OK DUCKDB_V2_ERROR_NONE
#define LIMIT (1u << 30)

typedef duckdb_v2_arrow_exporter_handle export_handle;
typedef duckdb_v2_data_chunk_handle chunk_handle;

static DUCKDB_V2_ERROR invalid(error_handle *err, const char *message) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, message);
}

static DUCKDB_V2_ERROR oom(error_handle *err) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "Arrow allocation failed or exceeded 1 GiB");
}

typedef struct {
    const char *format;
    size_t width;
} layout;

static layout arrow_layout(uint64_t kind) {
    switch (kind) {
    case IB_BOOL: return (layout){"b", 0};
    case IB_TINYINT: return (layout){"c", 1};
    case IB_SMALLINT: return (layout){"s", 2};
    case IB_INTEGER: return (layout){"i", 4};
    case IB_BIGINT: return (layout){"l", 8};
    case IB_UTINYINT: return (layout){"C", 1};
    case IB_USMALLINT: return (layout){"S", 2};
    case IB_UINTEGER: return (layout){"I", 4};
    case IB_UBIGINT: return (layout){"L", 8};
    case IB_FLOAT: return (layout){"f", 4};
    case IB_DOUBLE: return (layout){"g", 8};
    case IB_DATE: return (layout){"tdD", 4};
    case IB_TIME: return (layout){"ttu", 8};
    case IB_TIMESTAMP_S: return (layout){"tss:", 8};
    case IB_TIMESTAMP_MS: return (layout){"tsm:", 8};
    case IB_TIMESTAMP: return (layout){"tsu:", 8};
    case IB_TIMESTAMP_NS: return (layout){"tsn:", 8};
    case IB_TIMESTAMPTZ: return (layout){"tsu:UTC", 8};
    case IB_TIMESTAMPTZ_NS: return (layout){"tsn:UTC", 8};
    case IB_INTERVAL: return (layout){"tin", 16};
    case IB_VARCHAR: case IB_JSON: return (layout){"u", 0};
    case IB_BLOB: return (layout){"z", 0};
    case IB_HUGEINT: case IB_UHUGEINT: return (layout){"d:38,0", 16};
    default: return ib_decimal(kind) ? (layout){"d", 16} : (layout){0};
    }
}

static void release_schema(struct ArrowSchema *s) {
    if (!s || !s->release) return;
    for (int64_t i = 0; i < s->n_children; ++i) {
        release_schema(s->children[i]);
        free(s->children[i]);
    }
    free(s->children);
    free((void *)s->format);
    free((void *)s->name);
    *s = (struct ArrowSchema){0};
}

static void release_array(struct ArrowArray *a) {
    if (!a || !a->release) return;
    for (int64_t i = 0; i < a->n_children; ++i) {
        release_array(a->children[i]);
        free(a->children[i]);
    }
    free(a->children);
    for (int64_t i = 0; i < a->n_buffers; ++i) free((void *)a->buffers[i]);
    free(a->buffers);
    *a = (struct ArrowArray){0};
}

/* A pending batch grows with the input, even when the requested batch size
   is huge. Completed batches stay in FIFO order until handed to the caller.
   Charge buffers and metadata across the whole queue. */
typedef struct batch {
    struct batch *next;
    struct ArrowArray root;
    size_t bytes;
    size_t capacity[][3];
} batch;

typedef struct {
    struct _duckdb_v2_arrow_exporter handle;
    idx_t count, batch_size;
    type_handle *types;
    char **names;
    batch *first, *last, *pending;
    size_t bytes;
    bool failed;
} exporter;

static DUCKDB_V2_ERROR exporter_destroy(export_handle *handle) {
    if (!handle || !*handle) return OK;
    exporter *e = (exporter *)*handle;
    for (idx_t i = 0; i < e->count; ++i) {
        ib_release(ib_logical(e->types[i]));
        free(e->names[i]);
    }
    free(e->types);
    free(e->names);
    while (e->first) {
        batch *b = e->first;
        e->first = b->next;
        release_array(&b->root);
        free(b);
    }
    free(e);
    *handle = NULL;
    return OK;
}

static DUCKDB_V2_ERROR exporter_create(duckdb_v2_context_handle context, const type_handle *types,
                                       const duckdb_v2_str *names, idx_t count, idx_t batch_size,
                                       export_handle *out, error_handle *err) {
    if (out) *out = NULL;
    if (!context || !out || count > 1024 || (count && (!types || !names)))
        return invalid(err, "invalid Arrow exporter arguments");
    exporter *e = calloc(1, sizeof(*e));
    if (!e) return oom(err);
    export_handle handle = &e->handle;
    e->batch_size = batch_size;
    e->types = calloc(count, sizeof(*e->types));
    e->names = calloc(count, sizeof(*e->names));
    if (count && (!e->types || !e->names)) goto fail;
    for (idx_t i = 0; i < count; ++i) {
        logical *t = ib_logical(types[i]);
        duckdb_v2_str name = names[i];
        if (!t || !arrow_layout(t->kind).format || name.len > 4095 ||
            (name.len && (!ib_duck_utf8(name.ptr, name.len) || memchr(name.ptr, 0, name.len)))) {
            exporter_destroy(&handle);
            return invalid(err, "invalid Arrow column name or unsupported Arrow type");
        }
        e->names[i] = strndup(name.ptr ? name.ptr : "", name.len);
        if (!e->names[i]) goto fail;
        e->types[i] = &ib_retain(t)->handle;
        ++e->count;
    }
    *out = handle;
    return OK;
fail:
    exporter_destroy(&handle);
    return oom(err);
}

static DUCKDB_V2_ERROR exporter_get_schema(export_handle handle, struct ArrowSchema *out, error_handle *err) {
    exporter *e = (exporter *)handle;
    if (!e || !out) return invalid(err, "Arrow exporter and schema required");
    *out = (struct ArrowSchema){.release = release_schema, .format = strdup("+s"), .name = strdup("duckdb_query_result")};
    out->children = calloc(e->count, sizeof(*out->children));
    if (!out->name || !out->format || (e->count && !out->children)) goto fail;
    for (idx_t i = 0; i < e->count; ++i) {
        struct ArrowSchema *field = calloc(1, sizeof(*field));
        if (!field) goto fail;
        out->children[out->n_children++] = field;
        uint64_t kind = ib_logical(e->types[i])->kind;
        char decimal[32];
        const char *format = arrow_layout(kind).format;
        if (ib_decimal(kind)) {
            snprintf(decimal, sizeof(decimal), "d:%u,%u,128", (unsigned)(kind >> 8) & 255, (unsigned)kind & 255);
            format = decimal;
        }
        *field = (struct ArrowSchema){.release = release_schema, .flags = 2,
                                      .format = strdup(format), .name = strdup(e->names[i])};
        if (!field->name || !field->format) goto fail;
    }
    return OK;
fail:
    release_schema(out);
    return oom(err);
}

static bool begin_batch(exporter *e) {
    size_t size = sizeof(batch) + e->count * sizeof(size_t[3]);
    size_t bytes = size + sizeof(void *) + e->count * (sizeof(struct ArrowArray) + 4 * sizeof(void *));
    if (bytes > LIMIT - e->bytes) return false;
    batch *b = calloc(1, size);
    if (!b) return false;
    struct ArrowArray *root = &b->root;
    root->release = release_array;
    root->buffers = calloc(1, sizeof(*root->buffers));
    root->children = calloc(e->count, sizeof(*root->children));
    if (!root->buffers || (e->count && !root->children)) goto fail;
    root->n_buffers = 1;
    for (idx_t i = 0; i < e->count; ++i) {
        struct ArrowArray *a = calloc(1, sizeof(*a));
        if (!a) goto fail;
        root->children[root->n_children++] = a;
        a->release = release_array;
        a->buffers = calloc(3, sizeof(*a->buffers));
        if (!a->buffers) goto fail;
        uint64_t k = ib_logical(e->types[i])->kind;
        a->n_buffers = k == IB_VARCHAR || k == IB_JSON || k == IB_BLOB ? 3 : 2;
    }
    b->bytes = bytes;
    e->bytes += bytes;
    if (e->last) e->last->next = b;
    else e->first = b;
    e->last = e->pending = b;
    return true;
fail:
    release_array(root);
    free(b);
    return false;
}

static void *reserve(exporter *e, idx_t col, int index, size_t bytes) {
    batch *b = e->pending;
    struct ArrowArray *a = b->root.children[col];
    size_t old = b->capacity[col][index];
    if (!bytes) bytes = 1;
    if (bytes <= old) return (void *)a->buffers[index];
    if (bytes - old > LIMIT - e->bytes) return NULL;
    if (bytes < old * 2 && old <= LIMIT - e->bytes) bytes = old * 2;
    void *data = realloc((void *)a->buffers[index], bytes);
    if (!data) return NULL;
    memset((uint8_t *)data + old, 0, bytes - old);
    a->buffers[index] = data;
    b->capacity[col][index] = bytes;
    b->bytes += bytes - old;
    e->bytes += bytes - old;
    return data;
}

static DUCKDB_V2_ERROR append_column(exporter *e, idx_t col, duckdb_v2_vector_view v, idx_t start, idx_t count,
                                     error_handle *err) {
    struct ArrowArray *a = e->pending->root.children[col];
    uint64_t kind = ib_logical(e->types[col])->kind;
    size_t width = arrow_layout(kind).width;
    idx_t end = a->length + count;
    if (end > INT32_MAX) return invalid(err, "Arrow batch too large");
    uint8_t *mask = reserve(e, col, 0, (end + 7) / 8);
    size_t bytes = a->n_buffers == 3 ? (end + 1) * sizeof(int32_t) : width ? end * width : (end + 7) / 8;
    uint8_t *data = reserve(e, col, 1, bytes);
    if (!mask || !data) return oom(err);
    int32_t *offsets = (int32_t *)data;
    if (a->n_buffers == 3 && !reserve(e, col, 2, 1)) return oom(err);
    for (idx_t i = 0; i < count; ++i) {
        idx_t j = start + i, row = a->length + i;
        if (a->n_buffers == 3) offsets[row + 1] = offsets[row];
        if (v.validity && !(v.validity[j / 64] & (UINT64_C(1) << (j % 64)))) {
            ++a->null_count;
            continue;
        }
        mask[row / 8] |= 1u << (row % 8);
        if (kind == IB_BOOL) {
            if (((const uint8_t *)v.data)[j]) data[row / 8] |= 1u << (row % 8);
        } else if (a->n_buffers == 3) {
            const duckdb_v2_bytes *s = (const duckdb_v2_bytes *)v.data + j;
            uint32_t n = s->value.inlined.length;
            const char *p = n <= DUCKDB_V2_BYTES_INLINE_LENGTH ? s->value.inlined.inlined : s->value.pointer.ptr;
            if ((n && !p) || n > (uint32_t)(INT32_MAX - offsets[row])) return invalid(err, "invalid Arrow string");
            offsets[row + 1] += n;
            void *dst = reserve(e, col, 2, offsets[row + 1]);
            if (!dst) return oom(err);
            if (n) memcpy((uint8_t *)dst + offsets[row], p, n);
        } else if (kind == IB_INTERVAL) {
            duckdb_v2_interval_t x = ((const duckdb_v2_interval_t *)v.data)[j];
            if (x.micros > INT64_MAX / 1000 || x.micros < INT64_MIN / 1000)
                return invalid(err, "Arrow interval out of range");
            x.micros *= 1000;
            ((duckdb_v2_interval_t *)data)[row] = x;
        } else if (ib_decimal(kind) && ((kind >> 8) & 255) <= 18) {
            unsigned digits = (kind >> 8) & 255;
            int64_t x = digits <= 4 ? ((const int16_t *)v.data)[j] :
                        digits <= 9 ? ((const int32_t *)v.data)[j] : ((const int64_t *)v.data)[j];
            ((duckdb_v2_hugeint_t *)data)[row] = (duckdb_v2_hugeint_t){(uint64_t)x, x < 0 ? -1 : 0};
        } else {
            const uint8_t *p = (const uint8_t *)v.data + j * width;
            if (kind == IB_HUGEINT || kind == IB_UHUGEINT) {
                unsigned __int128 x, limit = 1;
                memcpy(&x, p, 16);
                if (kind == IB_HUGEINT && x >> 127) x = -x;
                for (int digit = 0; digit < 38; ++digit) limit *= 10;
                if (x >= limit) return invalid(err, "integer exceeds Arrow decimal128 precision");
            }
            memcpy(data + row * width, p, width);
        }
    }
    a->length = end;
    return OK;
}

static DUCKDB_V2_ERROR exporter_append(export_handle handle, chunk_handle *chunk, bool consume, bool flush,
                                       error_handle *err) {
    exporter *e = (exporter *)handle;
    if (!e || e->failed) return invalid(err, "invalid or failed Arrow exporter");
    if (!chunk || !*chunk) {
        if (!flush) return invalid(err, "missing Arrow input chunk");
        e->pending = NULL;
        return OK;
    }
    if (!ib_duck_chunk_matches(*chunk, e->types, e->count))
        return invalid(err, "chunk types do not match Arrow exporter");
    duckdb_ext_api_v2 api = {0};
    ib_duck_vectors_api(&api);
    idx_t rows = ib_duck_chunk_size(*chunk), capacity;
    DUCKDB_V2_ERROR rc = api.duckdb_v2_data_chunk_get_capacity(*chunk, &capacity, err);
    if (rc) return rc;
    if (rows > capacity) return invalid(err, "Arrow input exceeds column capacity");
    for (idx_t start = 0; start < rows;) {
        if (!e->pending && !begin_batch(e)) {
            e->failed = true;
            return oom(err);
        }
        struct ArrowArray *root = &e->pending->root;
        idx_t n = rows - start;
        if (e->batch_size && n > e->batch_size - root->length) n = e->batch_size - root->length;
        for (idx_t i = 0; i < e->count; ++i) {
            duckdb_v2_vector_view v;
            rc = api.duckdb_v2_vector_get_view(ib_duck_arg(*chunk, i), &v, err);
            if (!rc) rc = append_column(e, i, v, start, n, err);
            if (rc) {
                e->failed = true;
                return rc;
            }
        }
        root->length += n;
        if (!e->batch_size || (idx_t)root->length == e->batch_size) e->pending = NULL;
        start += n;
    }
    if (consume && api.duckdb_v2_data_chunk_destroy(chunk)) {
        e->failed = true;
        return invalid(err, "cannot consume borrowed Arrow input");
    }
    if (flush) e->pending = NULL;
    return OK;
}

static DUCKDB_V2_ERROR exporter_next_array(export_handle handle, struct ArrowArray *out, error_handle *err) {
    exporter *e = (exporter *)handle;
    if (!e || !out || e->failed) return invalid(err, "invalid Arrow exporter or array");
    *out = (struct ArrowArray){0};
    batch *b = e->first;
    if (!b || b == e->pending) return OK;
    *out = b->root;
    e->first = b->next;
    if (!e->first) e->last = NULL;
    e->bytes -= b->bytes;
    free(b);
    return OK;
}

typedef duckdb_v2_schema_handle schema_handle;
typedef duckdb_v2_arrow_importer_handle import_handle;

typedef struct {
    char *name;
    bool large, view;
} field;

typedef struct {
    struct _duckdb_v2_schema handle;
    atomic_size_t refs;
    idx_t count;
    type_handle *types;
    field fields[];
} schema;

static DUCKDB_V2_ERROR schema_destroy(schema_handle *handle) {
    if (!handle || !*handle) return OK;
    schema *s = (schema *)*handle;
    *handle = NULL;
    if (atomic_fetch_sub(&s->refs, 1) > 1) return OK;
    for (idx_t i = 0; i < s->count; ++i) {
        ib_release(ib_logical(s->types[i]));
        free(s->fields[i].name);
    }
    free(s->types);
    free(s);
    return OK;
}

static DUCKDB_V2_ERROR schema_get_count(schema_handle handle, idx_t *out, error_handle *err) {
    if (!handle || !out) return invalid(err, "schema and count required");
    *out = ((schema *)handle)->count;
    return OK;
}

static DUCKDB_V2_ERROR schema_get_field(schema_handle handle, idx_t i, duckdb_v2_identifier_t *name,
                                        type_handle *type, error_handle *err) {
    schema *s = (schema *)handle;
    if (name) *name = (duckdb_v2_identifier_t){0};
    if (type) *type = NULL;
    if (!s || i >= s->count || !name || !type) return invalid(err, "invalid schema field access");
    *name = (duckdb_v2_identifier_t){s->fields[i].name, strlen(s->fields[i].name)};
    *type = s->types[i];
    return OK;
}

typedef struct {
    struct _duckdb_v2_arrow_importer handle;
    factory_handle factory;
    schema_handle schema;
    idx_t batch_size, offset;
    struct ArrowArray input;
    bool consume, flush, failed;
    chunk_handle pending;
    size_t strings;
} importer;

static void release_input(importer *m) {
    if (m->consume && m->input.release) m->input.release(&m->input);
    m->input = (struct ArrowArray){0};
    m->offset = 0;
}

static DUCKDB_V2_ERROR importer_destroy(import_handle *handle) {
    if (!handle || !*handle) return OK;
    importer *m = (importer *)*handle;
    release_input(m);
    ib_duck_free_chunk(m->pending);
    schema_destroy(&m->schema);
    free(m);
    *handle = NULL;
    return OK;
}

static uint64_t import_kind(const char *format) {
    if (!format) return 0;
    if (!strcmp(format, "tss:")) return IB_TIMESTAMP_S;
    if (!strcmp(format, "tsm:")) return IB_TIMESTAMP_MS;
    if (!strcmp(format, "U") || !strcmp(format, "vu")) return IB_VARCHAR;
    if (!strcmp(format, "Z") || !strcmp(format, "vz")) return IB_BLOB;
    for (uint64_t k = IB_BOOL; k <= IB_INTERVAL; ++k) {
        const char *f = arrow_layout(k).format;
        if (f && k != IB_HUGEINT && k != IB_UHUGEINT && !strcmp(format, f)) return k;
    }
    if (strncmp(format, "d:", 2)) return 0;
    char *end;
    unsigned long precision = strtoul(format + 2, &end, 10);
    if (!precision || precision > 38 || *end != ',') return 0;
    const char *from = end + 1;
    unsigned long scale = strtoul(from, &end, 10);
    if (from == end || scale > precision || (*end && strcmp(end, ",128"))) return 0;
    return IB_DECIMAL(precision, scale);
}

static DUCKDB_V2_ERROR importer_create(duckdb_v2_context_handle context, struct ArrowSchema *input,
                                       idx_t batch_size, import_handle *out, error_handle *err) {
    if (out) *out = NULL;
    if (!context || !out || !input || !input->release || !input->format || strcmp(input->format, "+s") ||
        input->dictionary || !input->children || input->n_children <= 0 || input->n_children > 1024)
        return invalid(err, "expected an Arrow record batch schema");
    importer *m = calloc(1, sizeof(*m));
    if (!m) return oom(err);
    import_handle handle = &m->handle;
    m->factory = ib_duck_context_factory(context);
    m->batch_size = batch_size;
    schema *s = calloc(1, sizeof(*s) + input->n_children * sizeof(field));
    if (!s) goto fail;
    atomic_init(&s->refs, 1);
    m->schema = &s->handle;
    s->types = calloc(input->n_children, sizeof(*s->types));
    if (!s->types) goto fail;
    for (int64_t i = 0; i < input->n_children; ++i) {
        struct ArrowSchema *a = input->children[i];
        uint64_t k = a && a->release && !a->dictionary && !a->n_children ? import_kind(a->format) : 0;
        const char *name = a && a->name ? a->name : "";
        size_t n = strnlen(name, 4096);
        if (!k || n >= 4096 || !ib_duck_utf8(name, n)) {
            char message[160];
            snprintf(message, sizeof(message), "invalid or unsupported Arrow field %lld (%.60s)",
                     (long long)i, a && a->format ? a->format : "?");
            importer_destroy(&handle);
            return invalid(err, message);
        }
        logical *t = ib_leaf(k);
        if (!t) goto fail;
        s->types[s->count++] = &t->handle;
        s->fields[i].large = *a->format == 'U' || *a->format == 'Z';
        s->fields[i].view = *a->format == 'v';
        char generated[32];
        snprintf(generated, sizeof(generated), "v%lld", (long long)i);
        s->fields[i].name = strdup(n ? name : generated);
        if (!s->fields[i].name) goto fail;
    }
    *out = handle;
    return OK;
fail:
    importer_destroy(&handle);
    return oom(err);
}

static DUCKDB_V2_ERROR importer_get_schema(import_handle handle, schema_handle *out, error_handle *err) {
    if (out) *out = NULL;
    if (!handle || !out) return invalid(err, "Arrow importer and output schema required");
    schema *s = (schema *)((importer *)handle)->schema;
    atomic_fetch_add(&s->refs, 1);
    *out = &s->handle;
    return OK;
}

static bool valid_shape(const struct ArrowArray *a) {
    return a && a->release && !a->dictionary && a->length >= 0 && a->offset >= 0 &&
           a->length <= INT32_MAX && a->offset <= INT32_MAX && a->null_count >= -1 && a->null_count <= a->length &&
           (a->null_count <= 0 || (a->n_buffers > 0 && a->buffers && a->buffers[0]));
}

static DUCKDB_V2_ERROR importer_append(import_handle handle, struct ArrowArray *array, bool consume, bool flush,
                                       error_handle *err) {
    importer *m = (importer *)handle;
    if (!m || m->failed || (!array && !flush)) return invalid(err, "invalid Arrow importer or missing array");
    if (m->offset < (idx_t)m->input.length) return invalid(err, "drain previous Arrow array before appending");
    schema *s = (schema *)m->schema;
    if (array) {
        if (!valid_shape(array) || array->n_children != (int64_t)s->count || !array->children)
            return invalid(err, "invalid Arrow record batch");
        for (idx_t i = 0; i < s->count; ++i) {
            const struct ArrowArray *a = array->children[i];
            uint64_t k = ib_logical(s->types[i])->kind;
            int buffers = k == IB_VARCHAR || k == IB_BLOB ? 3 : 2;
            if (!valid_shape(a) || a->length != array->length || a->n_children ||
                (s->fields[i].view ? a->n_buffers < 3 || a->n_buffers > INT32_MAX : a->n_buffers != buffers) ||
                !a->buffers || (a->length && !a->buffers[1]))
                return invalid(err, "invalid Arrow column length or buffers");
        }
    }
    release_input(m);
    if (array) {
        m->input = *array;
        if (consume) array->release = NULL;
    }
    m->consume = consume;
    m->flush = flush;
    return OK;
}

static bool bit(const void *data, idx_t i) {
    return ((const uint8_t *)data)[i / 8] & (1u << (i % 8));
}

static bool present(const struct ArrowArray *a, idx_t i) {
    return !a->null_count || !a->n_buffers || !a->buffers || !a->buffers[0] || bit(a->buffers[0], a->offset + i);
}

static DUCKDB_V2_ERROR import_string(duckdb_ext_api_v2 *api, importer *m, const struct ArrowArray *a, idx_t j,
                                    duckdb_v2_vector_handle vector, duckdb_v2_bytes *out, field f, bool text,
                                    error_handle *err) {
    const char *p;
    size_t n;
    if (f.view) {
        /* An Arrow view contains either twelve inline bytes or a four-byte
           prefix followed by a variadic data buffer index and byte offset.
           The final C Data buffer holds the sizes of those data buffers. */
        const char *record = (const char *)a->buffers[1] + j * 16;
        int32_t len;
        memcpy(&len, record, sizeof(len));
        if (len < 0) return invalid(err, "negative Arrow view length");
        n = len;
        p = record + 4;
        if (n > 12) {
            int32_t index, offset;
            memcpy(&index, record + 8, sizeof(index));
            memcpy(&offset, record + 12, sizeof(offset));
            const int64_t *sizes = a->buffers[a->n_buffers - 1];
            if (!sizes || index < 0 || index >= a->n_buffers - 3 || offset < 0 ||
                !a->buffers[index + 2] || (int64_t)offset + len > sizes[index])
                return invalid(err, "invalid Arrow view buffer or offset");
            p = (const char *)a->buffers[index + 2] + offset;
            if (memcmp(p, record + 4, 4)) return invalid(err, "invalid Arrow view prefix");
        }
    } else {
        const int32_t *small = a->buffers[1];
        const int64_t *big = a->buffers[1];
        int64_t start = f.large ? big[j] : small[j], end = f.large ? big[j + 1] : small[j + 1];
        if (start < 0 || end < start || end > INT32_MAX || (end != start && !a->buffers[2]))
            return invalid(err, "invalid Arrow string offsets");
        n = end - start;
        p = n ? (const char *)a->buffers[2] + start : "";
    }
    if (n > LIMIT - m->strings) return oom(err);
    if (text && !ib_duck_utf8(p, n)) return invalid(err, "invalid UTF-8 in Arrow string");
    out->value.inlined.length = n;
    if (n <= DUCKDB_V2_BYTES_INLINE_LENGTH) {
        memcpy(out->value.inlined.inlined, p, n);
    } else {
        duckdb_v2_arena_handle arena;
        uint8_t *dest;
        DUCKDB_V2_ERROR rc = api->duckdb_v2_vector_get_arena(vector, &arena, err);
        if (!rc) rc = api->duckdb_v2_arena_allocate(arena, n, &dest, err);
        if (rc) return rc;
        memcpy(dest, p, n);
        memcpy(out->value.pointer.prefix, p, sizeof(out->value.pointer.prefix));
        out->value.pointer.ptr = (char *)dest;
    }
    m->strings += n;
    return OK;
}

static DUCKDB_V2_ERROR import_column(duckdb_ext_api_v2 *api, importer *m, idx_t col, idx_t before, idx_t count,
                                     error_handle *err) {
    schema *s = (schema *)m->schema;
    uint64_t k = ib_logical(s->types[col])->kind;
    const struct ArrowArray *a = m->input.children[col];
    duckdb_v2_vector_handle vector = ib_duck_arg(m->pending, col);
    DUCKDB_V2_ERROR rc = api->duckdb_v2_vector_set_size(vector, before + count, err);
    void *data;
    if (!rc) rc = api->duckdb_v2_vector_get_data_mutable(vector, &data, err);
    if (rc) return rc;
    size_t width = arrow_layout(k).width;
    for (idx_t i = 0; i < count; ++i) {
        idx_t row = before + i, from = m->offset + i, j = a->offset + from;
        if (!present(&m->input, from) || !present(a, from)) {
            rc = api->duckdb_v2_vector_set_null(vector, row, err);
        } else if (k == IB_BOOL) {
            ((uint8_t *)data)[row] = bit(a->buffers[1], j);
        } else if (k == IB_VARCHAR || k == IB_BLOB) {
            rc = import_string(api, m, a, j, vector, (duckdb_v2_bytes *)data + row,
                               s->fields[col], k == IB_VARCHAR, err);
        } else if (k == IB_INTERVAL) {
            duckdb_v2_interval_t x;
            memcpy(&x, (const uint8_t *)a->buffers[1] + j * width, width);
            x.micros /= 1000;
            ((duckdb_v2_interval_t *)data)[row] = x;
        } else if (ib_decimal(k)) {
            unsigned digits = (k >> 8) & 255;
            __int128 x, limit = 1;
            memcpy(&x, (const uint8_t *)a->buffers[1] + j * width, width);
            for (unsigned d = 0; d < digits; ++d) limit *= 10;
            if (x <= -limit || x >= limit) return invalid(err, "Arrow decimal exceeds precision");
            if (digits <= 4) ((int16_t *)data)[row] = (int16_t)x;
            else if (digits <= 9) ((int32_t *)data)[row] = (int32_t)x;
            else if (digits <= 18) ((int64_t *)data)[row] = (int64_t)x;
            else memcpy((uint8_t *)data + 16 * row, &x, 16);
        } else {
            memcpy((uint8_t *)data + row * width, (const uint8_t *)a->buffers[1] + j * width, width);
        }
        if (rc) return rc;
    }
    return OK;
}

/* Copy into native, writable chunk storage even for transferred arrays.
   This also lets one pending chunk span several disjoint Arrow allocations. */
static DUCKDB_V2_ERROR importer_next_chunk(import_handle handle, chunk_handle *out, error_handle *err) {
    importer *m = (importer *)handle;
    if (out) *out = NULL;
    if (!m || !out || m->failed) return invalid(err, "invalid Arrow importer or chunk result");
    duckdb_ext_api_v2 api = {0};
    ib_duck_vectors_api(&api);
    schema *s = (schema *)m->schema;
    idx_t before = m->pending ? ib_duck_chunk_size(m->pending) : 0;
    idx_t take = m->input.length - m->offset;
    if (m->batch_size && take > m->batch_size - before) take = m->batch_size - before;
    if (take) {
        DUCKDB_V2_ERROR rc = OK;
        if (!m->pending) rc = api.duckdb_v2_data_chunk_create(m->factory, s->types, s->count, &m->pending, err);
        for (idx_t i = 0; !rc && i < s->count; ++i)
            rc = import_column(&api, m, i, before, take, err);
        if (rc) {
            m->failed = true;
            return rc;
        }
        m->offset += take;
    }
    if (m->offset == (idx_t)m->input.length) release_input(m);
    if (m->pending && (m->flush || !m->batch_size || before + take == m->batch_size)) {
        *out = m->pending;
        m->pending = NULL;
        m->strings = 0;
    }
    return OK;
}

void ib_duck_arrow_api(duckdb_ext_api_v2 *api) {
    api->duckdb_v2_schema_destroy = schema_destroy;
    api->duckdb_v2_schema_get_count = schema_get_count;
    api->duckdb_v2_schema_get_field = schema_get_field;
    api->duckdb_v2_arrow_importer_create = importer_create;
    api->duckdb_v2_arrow_importer_get_schema = importer_get_schema;
    api->duckdb_v2_arrow_importer_append = importer_append;
    api->duckdb_v2_arrow_importer_next_chunk = importer_next_chunk;
    api->duckdb_v2_arrow_importer_destroy = importer_destroy;
    api->duckdb_v2_arrow_exporter_create = exporter_create;
    api->duckdb_v2_arrow_exporter_get_schema = exporter_get_schema;
    api->duckdb_v2_arrow_exporter_append = exporter_append;
    api->duckdb_v2_arrow_exporter_next_array = exporter_next_array;
    api->duckdb_v2_arrow_exporter_destroy = exporter_destroy;
}
