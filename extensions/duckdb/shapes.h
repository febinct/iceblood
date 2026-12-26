#ifndef IB_DUCK_SHAPES_H
#define IB_DUCK_SHAPES_H

#include "iceblood_extension.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* Child types are interned first. Each frozen signature or table binding
   owns a registry independent of the DuckDB handles used to construct it. */
typedef struct {
    uint64_t count;
    ib_nested_type types[1024];
    uint16_t nodes[1024];
    uint8_t depth[1024];
    size_t bytes;
} ib_registry;

static inline const ib_nested_type *ib_registry_get(const ib_registry *r, uint64_t tag) {
    uint64_t i = tag - IB_NESTED(0);
    return r && i < r->count ? &r->types[i] : NULL;
}

static inline void ib_registry_clear(ib_registry *r) {
    if (!r) return;
    for (uint64_t i = 0; i < r->count; ++i) free((void *)r->types[i].fields);
    r->count = 0;
    r->bytes = 0;
}

static inline uint64_t ib_registry_add(ib_registry *r, uint64_t kind, uint64_t count, const ib_field *fields) {
    bool geo = kind == IB_GEOMETRY || kind == IB_GEOGRAPHY;
    bool named = kind == IB_STRUCT || geo;
    if (!r || !fields || !count || count >= 4096 ||
        !(kind == IB_STRUCT || (kind == IB_LIST && count == 1) || (kind == IB_MAP && count == 2) ||
          (geo && count == 1 && fields[0].type == IB_BLOB))) return 0;
    size_t bytes = count * sizeof(ib_field);
    // A CRS descriptor represents a leaf. Its field is metadata only.
    unsigned nodes = geo ? 0 : 1, depth = geo ? 0 : 1;
    for (uint64_t j = 0; j < count; ++j) {
        uint64_t tag = fields[j].type;
        if (!tag) return 0;
        if (tag >= IB_NESTED(0)) {
            if (!ib_registry_get(r, tag)) return 0;
            uint64_t index = tag - IB_NESTED(0);
            nodes += r->nodes[index];
            unsigned levels = r->depth[index] + 1;
            if (depth < levels) depth = levels;
        } else ++nodes;
        if (nodes > 4096 || depth > 32) return 0;
        if (named) {
            if (!fields[j].name || (!geo && !*fields[j].name)) return 0;
            size_t length = strlen(fields[j].name);
            if (length >= 4096) return 0;
            bytes += length + 1;
        }
    }
    for (uint64_t i = 0; i < r->count; ++i) {
        const ib_nested_type *t = &r->types[i];
        if (kind != t->kind || count != t->count) continue;
        uint64_t j = 0;
        while (j < count && t->fields[j].type == fields[j].type &&
               (!named || !strcmp(t->fields[j].name, fields[j].name))) ++j;
        if (j == count) return ib_nested_type_id(i);
    }
    if (r->count >= 1024 || bytes > (64u << 20) - r->bytes) return 0;
    ib_field *copy = malloc(bytes);
    if (!copy) return 0;
    char *names = (char *)(copy + count);
    for (uint64_t j = 0; j < count; ++j) {
        copy[j] = (ib_field){NULL, fields[j].type};
        if (named) {
            size_t size = strlen(fields[j].name) + 1;
            copy[j].name = memcpy(names, fields[j].name, size);
            names += size;
        }
    }
    uint64_t index = r->count++;
    r->types[index] = (ib_nested_type){kind, count, copy};
    r->nodes[index] = (uint16_t)nodes;
    r->depth[index] = (uint8_t)depth;
    r->bytes += bytes;
    return ib_nested_type_id(index);
}

#endif
