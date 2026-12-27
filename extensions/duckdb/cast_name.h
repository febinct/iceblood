#ifndef IB_DUCK_CAST_NAME_H
#define IB_DUCK_CAST_NAME_H

#include <stdio.h>

/* Aliases distinguish conversions with the same physical source and target.
   Keep JSON's own carrier and reserve zero cost for explicit-only casts. */
static inline bool ib_cast_name(char name[4096], const char *from, const char *to, int64_t cost) {
    static const char digits[] = "0123456789abcdef";
    size_t n = 5;
    memcpy(name, "cast_", n);
    const char *alias[] = {from, to};
    for (size_t i = 0; i < 2; ++i) {
        for (const unsigned char *p = (const unsigned char *)alias[i]; p && *p; ++p) {
            if (n > 4092) return false;
            name[n++] = digits[*p >> 4];
            name[n++] = digits[*p & 15];
        }
        if (n >= 4095) return false;
        name[n++] = '_';
    }
    int written = snprintf(name + n, 4096 - n, "%llu", cost < 0 ? 0ULL : (unsigned long long)cost + 1);
    return written > 0 && (size_t)written < 4096 - n;
}

#endif
