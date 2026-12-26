#ifndef IB_DUCKDB_V1_COPY_H
#define IB_DUCKDB_V1_COPY_H
#include "bridge.h"

typedef struct {
    struct copy_function *first;
    size_t count;
} ib_duck_copies;

ib_duck_copies *ib_duck_loading_copies(duckdb_connection con);
void ib_duck_copy_api(duckdb_ext_api_v1 *api);
void ib_duck_copy_functions(ib_duck_copies *copies, ib_function *out);
void ib_duck_copies_close(ib_duck_copies *copies);

int32_t ib_duck_copy_from(ib_call *call, ib_duck_function *fn);

#endif
