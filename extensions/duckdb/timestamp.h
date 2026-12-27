#ifndef IB_DUCKDB_TIMESTAMP_H
#define IB_DUCKDB_TIMESTAMP_H

#include "iceblood_extension.h"

/* Iceblood keeps whole seconds and milliseconds in microseconds, including
   inside packed children. DuckDB vectors and values count the declared unit.
   Infinities have the same encoding in all three units. */
static inline bool ib_coarse_timestamp(uint64_t tag) {
    return tag == IB_TIMESTAMP_S || tag == IB_TIMESTAMP_MS;
}

static inline int64_t ib_timestamp_ticks(uint64_t tag, int64_t micros) {
    if (micros == INT64_MAX || micros == -INT64_MAX) return micros;
    if (tag == IB_TIMESTAMP_S) return micros / 1000000;
    if (tag == IB_TIMESTAMP_MS) return micros / 1000;
    return micros;
}

static inline bool ib_timestamp_micros(uint64_t tag, int64_t ticks, int64_t *micros) {
    if (ticks == INT64_MAX || ticks == -INT64_MAX || !ib_coarse_timestamp(tag)) {
        *micros = ticks;
        return true;
    }
    int64_t unit = tag == IB_TIMESTAMP_S ? 1000000 : 1000;
    if (ticks > INT64_MAX / unit || ticks < INT64_MIN / unit) return false;
    *micros = ticks * unit;
    return true;
}

#endif
