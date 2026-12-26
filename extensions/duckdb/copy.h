#ifndef IB_DUCKDB_COPY_H
#define IB_DUCKDB_COPY_H

#include "bridge.h"

typedef struct ib_duck_copy ib_duck_copy;
ib_duck_copy **ib_duck_copy_list(duckdb_v2_extension_handle module);
void ib_duck_copy_api(duckdb_ext_api_v2 *api);
size_t ib_duck_copy_functions(ib_duck_copy *copies, duckdb_v2_context_handle context, ib_function *out);
void ib_duck_copy_release(ib_duck_copy *copies);
void ib_duck_copy_destroy(ib_duck_copy *copies);

#endif
