#ifndef IB_DUCKDB_FILES_H
#define IB_DUCKDB_FILES_H

#include "bridge.h"

duckdb_v2_file_system_handle ib_duck_file_system(duckdb_v2_context_handle context);
void ib_duck_files_api(duckdb_ext_api_v2 *api);

#endif
