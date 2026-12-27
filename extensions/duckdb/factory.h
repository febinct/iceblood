#ifndef IB_DUCKDB_FACTORY_H
#define IB_DUCKDB_FACTORY_H

#include "factory_services.h"

#ifdef __cplusplus
extern "C" {
#endif
duckdb_v2_factory_handle ib_factory_create(duckdb_v2_extension_handle m, const ib_factory_services_v1 *services);
void ib_factory_detach(duckdb_v2_factory_handle f);
void ib_factory_destroy(duckdb_v2_factory_handle f);
duckdb_v2_extension_handle ib_factory_module(duckdb_v2_factory_handle f);
const char *ib_factory_start(duckdb_v2_factory_handle f, void (*entry)(duckdb_v2_extension_input *),
                             duckdb_v2_extension_input *input);
#ifdef __cplusplus
}
#endif

#endif
