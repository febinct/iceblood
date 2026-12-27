#ifndef IB_DUCKDB_V1_REPLACEMENTS_H
#define IB_DUCKDB_V1_REPLACEMENTS_H
#include "bridge.h"

typedef struct {
    struct replacement *first, *last;
    ib_duck_config *config;
    char name[32 + 2 * 256];
} ib_duck_replacements;

ib_duck_replacements *ib_duck_loading_replacements(duckdb_database db);
void ib_duck_replacements_api(duckdb_ext_api_v1 *api);
ib_function ib_duck_replacements_function(ib_duck_replacements *list, const char *module);
void ib_duck_replacements_close(ib_duck_replacements *list);

#endif
