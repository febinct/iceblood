#define _POSIX_C_SOURCE 200809L
#include "bridge.h"
#include "arrow.h"

#include <stdio.h>

/* DuckDB clients such as duckdb-rs request a struct schema and export
   each fetched chunk as an Arrow record batch. Both exports own their
   memory independently of the options, chunk, result and connection. */
static duckdb_arrow_options new_options(void) {
    duckdb_arrow_options options = malloc(sizeof(*options));
    if (!options) ib_duck_error("out of memory allocating Arrow options");
    else options->internal_ptr = NULL;
    return options;
}

static duckdb_arrow_options result_options(duckdb_result *r) {
    return r && r->internal_data ? new_options() : NULL;
}

static void connection_options(duckdb_connection con, duckdb_arrow_options *out) {
    if (out) *out = con ? new_options() : NULL;
}

static void destroy_options(duckdb_arrow_options *options) {
    if (options) {
        free(*options);
        *options = NULL;
    }
}

static void release_schema(struct ArrowSchema *s) {
    if (!s || !s->release) return;
    for (int64_t i = 0; i < s->n_children; ++i) {
        release_schema(s->children[i]);
        free(s->children[i]);
    }
    free(s->children);
    free((void *)s->name);
    free((void *)s->format);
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

typedef struct {
    const char *format;
    size_t width;
} layout;

static layout arrow_layout(duckdb_type type) {
    switch (type) {
    case DUCKDB_TYPE_BOOLEAN: return (layout){"b", 0};
    case DUCKDB_TYPE_TINYINT: return (layout){"c", 1};
    case DUCKDB_TYPE_SMALLINT: return (layout){"s", 2};
    case DUCKDB_TYPE_INTEGER: return (layout){"i", 4};
    case DUCKDB_TYPE_BIGINT: return (layout){"l", 8};
    case DUCKDB_TYPE_UTINYINT: return (layout){"C", 1};
    case DUCKDB_TYPE_USMALLINT: return (layout){"S", 2};
    case DUCKDB_TYPE_UINTEGER: return (layout){"I", 4};
    case DUCKDB_TYPE_UBIGINT: return (layout){"L", 8};
    case DUCKDB_TYPE_FLOAT: return (layout){"f", 4};
    case DUCKDB_TYPE_DOUBLE: return (layout){"g", 8};
    case DUCKDB_TYPE_DATE: return (layout){"tdD", 4};
    case DUCKDB_TYPE_TIME: return (layout){"ttu", 8};
    case DUCKDB_TYPE_TIMESTAMP: return (layout){"tsu:", 8};
    case DUCKDB_TYPE_TIMESTAMP_TZ: return (layout){"tsu:UTC", 8};
    case DUCKDB_TYPE_TIMESTAMP_NS: return (layout){"tsn:", 8};
    case DUCKDB_TYPE_TIMESTAMP_TZ_NS: return (layout){"tsn:UTC", 8};
    case DUCKDB_TYPE_INTERVAL: return (layout){"tin", 16};
    case DUCKDB_TYPE_HUGEINT: case DUCKDB_TYPE_UHUGEINT: case DUCKDB_TYPE_DECIMAL:
        return (layout){"d:38,0", 16};
    case DUCKDB_TYPE_VARCHAR: return (layout){"u", 0};
    case DUCKDB_TYPE_BLOB: return (layout){"z", 0};
    case DUCKDB_TYPE_LIST: return (layout){"+l", 0};
    default: return (layout){0};
    }
}

static duckdb_error_data invalid(const char *msg) {
    return ib_duck_error_data(DUCKDB_ERROR_INVALID_INPUT, msg);
}

static const char *export_field(duckdb_ext_api_v1 *api, duckdb_logical_type logical, const char *name,
                                struct ArrowSchema *field) {
    const char *oom = "out of memory exporting Arrow schema";
    duckdb_type type = ib_duck_type_id(logical);
    const char *format = arrow_layout(type).format;
    if (!format || !name) return "unsupported DuckDB Arrow column type or missing name";
    char decimal[32];
    if (type == DUCKDB_TYPE_DECIMAL) {
        snprintf(decimal, sizeof(decimal), "d:%u,%u", api->duckdb_decimal_width(logical),
                 api->duckdb_decimal_scale(logical));
        format = decimal;
    }
    *field = (struct ArrowSchema){.release = release_schema, .format = strdup(format),
                                  .flags = 2, .name = strdup(name)};
    if (!field->name || !field->format) return oom;
    if (type == DUCKDB_TYPE_LIST) {
        field->children = calloc(1, sizeof(*field->children));
        if (!field->children || !(field->children[0] = calloc(1, sizeof(*field->children[0])))) return oom;
        field->n_children = 1;
        return export_field(api, ib_duck_member(logical, 0), "item", field->children[0]);
    }
    return NULL;
}

static duckdb_error_data to_arrow_schema(duckdb_arrow_options options, duckdb_logical_type *types,
                                         const char **names, idx_t count, struct ArrowSchema *out) {
    if (!options || !out || count > 1024 || (count && (!types || !names)))
        return invalid("invalid DuckDB Arrow schema arguments");
    duckdb_ext_api_v1 api = {0};
    ib_duck_types_api(&api);
    *out = (struct ArrowSchema){.release = release_schema, .format = strdup("+s"), .name = strdup("duckdb_query_result")};
    if (count) out->children = calloc(count, sizeof(*out->children));
    if (!out->format || !out->name || (count && !out->children)) goto oom;
    for (idx_t i = 0; i < count; ++i) {
        struct ArrowSchema *field = calloc(1, sizeof(*field));
        if (!field) goto oom;
        out->children[out->n_children++] = field;
        const char *err = export_field(&api, types[i], names[i], field);
        if (err) {
            release_schema(out);
            return invalid(err);
        }
    }
    return NULL;
oom:
    release_schema(out);
    return ib_duck_error_data(DUCKDB_ERROR_OUT_OF_MEMORY, "out of memory exporting Arrow schema");
}

/* Limit total physical bytes, including repeated string data. Keep even
   empty buffers addressable for consumers that import zero-length slices. */
static void *allocate_buffer(struct ArrowArray *a, size_t index, size_t bytes, size_t *left) {
    if (!bytes) bytes = 1;
    if (bytes > *left) return NULL;
    *left -= bytes;
    void *p = calloc(1, bytes);
    if (p) a->buffers[index] = p;
    return p;
}

static bool valid(uint64_t *mask, idx_t i) {
    return !mask || (mask[i / 64] & (UINT64_C(1) << (i % 64)));
}

static const char *export_column(duckdb_ext_api_v1 *api, duckdb_vector vector, duckdb_logical_type logical,
                                 idx_t n, struct ArrowArray *a, size_t *left) {
    const char *oom = "Arrow column allocation failed or exceeded 1 GiB";
    duckdb_type type = ib_duck_type_id(logical);
    layout l = arrow_layout(type);
    if (!l.format) return "unsupported DuckDB Arrow column type";
    bool variable = type == DUCKDB_TYPE_VARCHAR || type == DUCKDB_TYPE_BLOB;
    a->length = n;
    a->buffers = calloc(variable ? 3 : 2, sizeof(*a->buffers));
    if (!a->buffers) return oom;
    a->n_buffers = variable ? 3 : 2;
    uint64_t *mask = api->duckdb_vector_get_validity(vector);
    if (mask) {
        void *copy = allocate_buffer(a, 0, (n + 7) / 8, left);
        if (!copy) return oom;
        memcpy(copy, mask, (n + 7) / 8);
        for (idx_t i = 0; i < n; ++i) a->null_count += !valid(mask, i);
    }
    const void *data = api->duckdb_vector_get_data(vector);
    if (type == DUCKDB_TYPE_LIST) {
        /* Query vectors store the child in row order. Check the offsets
           before exporting a caller-supplied vector as a contiguous list. */
        idx_t size = api->duckdb_list_vector_get_size(vector);
        duckdb_vector child = api->duckdb_list_vector_get_child(vector);
        if (size > INT32_MAX || !ib_duck_vector_type(child, size)) return "invalid Arrow list child";
        int32_t *offsets = allocate_buffer(a, 1, (n + 1) * sizeof(*offsets), left);
        if (!offsets) return oom;
        const duckdb_list_entry *entries = data;
        idx_t end = 0;
        for (idx_t i = 0; i < n; ++i) {
            if (valid(mask, i) && entries[i].length) {
                if (entries[i].offset != end || entries[i].length > size - end)
                    return "non-contiguous Arrow list";
                end += entries[i].length;
            }
            offsets[i + 1] = (int32_t)end;
        }
        a->children = calloc(1, sizeof(*a->children));
        if (!a->children || !(a->children[0] = calloc(1, sizeof(*a->children[0])))) return oom;
        a->n_children = 1;
        a->children[0]->release = release_array;
        return export_column(api, child, ib_duck_member(logical, 0), end, a->children[0], left);
    }
    if (variable) {
        int32_t *offsets = allocate_buffer(a, 1, (n + 1) * sizeof(int32_t), left);
        if (!offsets) return oom;
        duckdb_string_t *s = api->duckdb_vector_get_data(vector);
        for (idx_t i = 0; i < n; ++i) {
            size_t size = valid(mask, i) ? api->duckdb_string_t_length(s[i]) : 0;
            if (size > (size_t)(INT32_MAX - offsets[i])) return "Arrow string data exceeds offset range";
            offsets[i+1] = offsets[i] + (int32_t)size;
        }
        char *bytes = allocate_buffer(a, 2, offsets[n], left);
        if (!bytes) return oom;
        for (idx_t i = 0; i < n; ++i)
            if (offsets[i+1] != offsets[i])
                memcpy(bytes + offsets[i], api->duckdb_string_t_data(&s[i]), offsets[i+1] - offsets[i]);
        return NULL;
    }
    void *target = allocate_buffer(a, 1, l.width ? n * l.width : (n + 7) / 8, left);
    if (!target) return oom;
    if (type == DUCKDB_TYPE_BOOLEAN) {
        for (idx_t i = 0; i < n; ++i)
            if (valid(mask, i) && ((const uint8_t *)data)[i]) ((uint8_t *)target)[i / 8] |= 1u << (i % 8);
    } else if (type == DUCKDB_TYPE_INTERVAL) {
        for (idx_t i = 0; i < n; ++i) {
            if (!valid(mask, i)) continue;
            duckdb_interval x = ((const duckdb_interval *)data)[i];
            if (x.micros > INT64_MAX / 1000 || x.micros < INT64_MIN / 1000) return "Arrow interval out of range";
            x.micros *= 1000;
            ((duckdb_interval *)target)[i] = x;
        }
    } else if (type == DUCKDB_TYPE_DECIMAL && ib_duck_decimal_storage(logical) != DUCKDB_TYPE_HUGEINT) {
        duckdb_type physical = ib_duck_decimal_storage(logical);
        for (idx_t i = 0; i < n; ++i) {
            int64_t x = physical == DUCKDB_TYPE_SMALLINT ? ((const int16_t *)data)[i] :
                        physical == DUCKDB_TYPE_INTEGER ? ((const int32_t *)data)[i] : ((const int64_t *)data)[i];
            ((duckdb_hugeint *)target)[i] = (duckdb_hugeint){(uint64_t)x, x < 0 ? -1 : 0};
        }
    } else {
        memcpy(target, data, n * l.width);
        if (type == DUCKDB_TYPE_HUGEINT || type == DUCKDB_TYPE_UHUGEINT) {
            unsigned __int128 limit = 1;
            for (int i = 0; i < 38; ++i) limit *= 10;
            for (idx_t i = 0; i < n; ++i) {
                if (!valid(mask, i)) continue;
                unsigned __int128 x;
                memcpy(&x, (char *)target + i * 16, 16);
                if (type == DUCKDB_TYPE_HUGEINT && x >> 127) x = -x;
                if (x >= limit) return "integer exceeds Arrow decimal128 precision";
            }
        }
    }
    return NULL;
}

static duckdb_error_data data_chunk_to_arrow(duckdb_arrow_options options, duckdb_data_chunk chunk,
                                            struct ArrowArray *out) {
    if (!options || !chunk || !out) return invalid("invalid Arrow conversion arguments");
    duckdb_ext_api_v1 api = {0};
    ib_duck_vectors_api(&api);
    idx_t n = ib_duck_chunk_size(chunk), count = api.duckdb_data_chunk_get_column_count(chunk);
    if (n > IB_DUCK_VECTOR_SIZE || count > 1024) return invalid("Arrow chunk too large");
    *out = (struct ArrowArray){.release = release_array, .length = n};
    out->buffers = calloc(1, sizeof(*out->buffers));
    if (count) out->children = calloc(count, sizeof(*out->children));
    if (!out->buffers || (count && !out->children)) goto oom;
    out->n_buffers = 1;
    size_t left = 1u << 30;
    for (idx_t i = 0; i < count; ++i) {
        struct ArrowArray *a = calloc(1, sizeof(*a));
        if (!a) goto oom;
        out->children[out->n_children++] = a;
        a->release = release_array;
        duckdb_vector v = api.duckdb_data_chunk_get_vector(chunk, i);
        duckdb_logical_type type = ib_duck_vector_type(v, n);
        const char *err = type ? export_column(&api, v, type, n, a, &left) : "Arrow vector shorter than chunk";
        if (err) {
            release_array(out);
            return invalid(err);
        }
    }
    return NULL;
oom:
    release_array(out);
    return ib_duck_error_data(DUCKDB_ERROR_OUT_OF_MEMORY, "out of memory exporting Arrow batch");
}

void ib_duck_arrow_api(duckdb_ext_api_v1 *api) {
    api->duckdb_result_get_arrow_options = result_options;
    api->duckdb_connection_get_arrow_options = connection_options;
    api->duckdb_destroy_arrow_options = destroy_options;
    api->duckdb_to_arrow_schema = to_arrow_schema;
    api->duckdb_data_chunk_to_arrow = data_chunk_to_arrow;
}
