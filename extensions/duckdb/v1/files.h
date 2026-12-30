#ifndef IB_DUCKDB_V1_FILES_H
#define IB_DUCKDB_V1_FILES_H

#include "bridge.h"

/* A table can retain a file across bind, initialization and execution.
   Reclaim abandoned resources only after all three state destructors. */
typedef struct ib_duck_resource {
    struct ib_duck_resource *next, **prev;
    void *object;
    int fd;
} ib_duck_resource;

typedef struct {
    ib_duck_resource *first;
} ib_duck_files;

void ib_duck_track(ib_duck_files *files, ib_duck_resource *item, void *object, int fd);
void ib_duck_release(ib_duck_resource *item);
void ib_duck_release_files(ib_duck_files *files);

duckdb_client_context ib_duck_table_context(ib_duck_config *config, ib_duck_files *files);
ib_duck_files *ib_duck_context_files(duckdb_client_context ctx);
duckdb_error_data ib_duck_empty_error(void);
void ib_duck_files_api(duckdb_ext_api_v1 *api);

#endif
