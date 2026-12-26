#ifndef IB_DUCK_GEOMETRY_H
#define IB_DUCK_GEOMETRY_H

#include "packed.h"

// Normalize BLOB casts to little-endian ISO WKB in a private copy. EWKB
// SRIDs are discarded (the CRS belongs to the logical type). The write
// cursor never passes the read cursor, even inside a mixed-endian collection.
typedef struct { uint8_t *p; size_t n, read, written; } ib_wkb_cursor;

static inline uint32_t ib_wkb_word(ib_wkb_cursor *c, bool little) {
    uint32_t x = 0;
    for (unsigned i = 0; i < 4; ++i)
        x |= (uint32_t)c->p[c->read++] << (8 * (little ? i : 3 - i));
    return x;
}

static inline void ib_wkb_put(ib_wkb_cursor *c, uint32_t x) {
    for (unsigned i = 0; i < 4; ++i) c->p[c->written++] = (uint8_t)(x >> (8 * i));
}

static inline bool ib_wkb_count(ib_wkb_cursor *c, bool little, uint32_t *out) {
    if (c->n - c->read < 4) return false;
    *out = ib_wkb_word(c, little);
    ib_wkb_put(c, *out);
    return true;
}

static inline bool ib_wkb_part(ib_wkb_cursor *c, unsigned depth, unsigned required, unsigned dimensions) {
    if (depth >= 16 || c->n - c->read < 5) return false;
    uint8_t little = c->p[c->read++];
    if (little > 1) return false;
    uint32_t header = ib_wkb_word(c, little);
    uint32_t type = header & 0x1fffffff, kind = type % 1000, flags = type / 1000;
    if (header & 0x80000000) flags |= 1;
    if (header & 0x40000000) flags |= 2;
    if (flags > 3 || !kind || kind > 7 || (required && kind != required) || (depth && dimensions != flags)) return false;
    if (header & 0x20000000) {
        if (c->n - c->read < 4) return false;
        c->read += 4;
    }
    c->p[c->written++] = 1;
    ib_wkb_put(c, kind + 1000 * flags);
    uint32_t parts = 1;
    if (kind >= 3 && !ib_wkb_count(c, little, &parts)) return false;
    for (uint32_t i = 0; i < parts; ++i) {
        if (kind > 3) {
            if (!ib_wkb_part(c, depth + 1, kind == 7 ? 0 : kind - 3, flags)) return false;
            continue;
        }
        uint32_t points = 1;
        if (kind > 1 && !ib_wkb_count(c, little, &points)) return false;
        size_t width = 8 * (2 + (flags & 1) + (flags >> 1));
        if (points > (c->n - c->read) / width) return false;
        size_t n = points * width;
        if (little) {
            if (c->read != c->written) memmove(c->p + c->written, c->p + c->read, n);
            c->written += n;
            c->read += n;
        } else {
            for (size_t j = 0; j < n; j += 8) {
                uint8_t word[8];
                memcpy(word, c->p + c->read, 8);
                c->read += 8;
                for (size_t k = 0; k < 8; ++k) c->p[c->written++] = word[7-k];
            }
        }
    }
    return true;
}

static inline bool ib_wkb(char *data, size_t *size) {
    ib_wkb_cursor cursor = {(uint8_t *)data, *size, 0, 0};
    if (!ib_wkb_part(&cursor, 0, 0, 0) || cursor.read != *size) return false;
    *size = cursor.written;
    return true;
}

#endif
