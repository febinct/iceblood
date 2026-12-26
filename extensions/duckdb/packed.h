#ifndef IB_DUCK_PACKED_H
#define IB_DUCK_PACKED_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* No alignment requirement, including after a validity byte. */
typedef struct { const uint8_t *data; size_t size, at; } ib_reader;
typedef struct { uint8_t *data; size_t size, capacity; } ib_writer;

static inline bool ib_read(ib_reader *r, void *out, size_t size) {
    if (r->at > r->size || size > r->size - r->at) return false;
    if (size) memcpy(out, r->data + r->at, size);
    r->at += size;
    return true;
}

static inline bool ib_read_u8(ib_reader *r, uint8_t *out) {
    return ib_read(r, out, 1);
}

static inline bool ib_read_u32(ib_reader *r, uint32_t *out) {
    uint8_t b[4];
    if (!ib_read(r, b, sizeof(b))) return false;
    *out = b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    return true;
}

static inline bool ib_read_u64(ib_reader *r, uint64_t *out) {
    uint32_t lo, hi;
    if (!ib_read_u32(r, &lo) || !ib_read_u32(r, &hi)) return false;
    *out = lo | (uint64_t)hi << 32;
    return true;
}

static inline bool ib_write(ib_writer *w, const void *data, size_t size) {
    const size_t limit = 512u << 20;
    if (w->size > limit || size > limit - w->size) return false;
    if (w->size + size > w->capacity) {
        size_t cap = w->capacity ? w->capacity : 64;
        while (cap < w->size + size) cap = cap > limit / 2 ? limit : cap * 2;
        uint8_t *next = (uint8_t *)realloc(w->data, cap);
        if (!next) return false;
        w->data = next;
        w->capacity = cap;
    }
    if (size) memcpy(w->data + w->size, data, size);
    w->size += size;
    return true;
}

static inline bool ib_write_u8(ib_writer *w, uint8_t x) {
    return ib_write(w, &x, 1);
}

static inline bool ib_write_u32(ib_writer *w, uint32_t x) {
    const uint8_t b[] = {(uint8_t)x, (uint8_t)(x >> 8), (uint8_t)(x >> 16), (uint8_t)(x >> 24)};
    return ib_write(w, b, sizeof(b));
}

static inline bool ib_write_u64(ib_writer *w, uint64_t x) {
    return ib_write_u32(w, (uint32_t)x) && ib_write_u32(w, (uint32_t)(x >> 32));
}

#endif
