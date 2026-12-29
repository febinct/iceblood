#ifndef IB_DUCK_CONFIG_H
#define IB_DUCK_CONFIG_H

#include "bridge.h"

typedef struct {
    struct _duckdb_v2_config handle;
    duckdb_v2_context_handle context;
    duckdb_v2_factory_handle factory;
    const duckdb_ext_api_v2 *api;
    struct option *first;
    idx_t count;
    bool loading, updating, reset_to_default;
} ib_duck_config;

ib_duck_config *ib_duck_settings(duckdb_v2_extension_handle module);
void ib_duck_config_api(duckdb_ext_api_v2 *api);
bool ib_duck_config_init(ib_duck_config *config, duckdb_v2_context_handle context, duckdb_v2_factory_handle factory,
                         const duckdb_ext_api_v2 *api);
idx_t ib_duck_config_functions(ib_duck_config *config, ib_registry *registry, const char *module, ib_function *out);
void ib_duck_config_release(ib_duck_config *config);
void ib_duck_config_destroy(ib_duck_config *config);

#endif
