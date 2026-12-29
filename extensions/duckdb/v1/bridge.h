#ifndef IB_DUCKDB_V1_BRIDGE_H
#define IB_DUCKDB_V1_BRIDGE_H

#include "iceblood_extension.h"
#include "../shapes.h"
#define DUCKDB_BUILD_STATIC_EXTENSION
#include <duckdb_extension.h>

typedef struct {
    struct module *owner;
    struct config_option *first;
    duckdb_ext_api_v1 *api;
    size_t count;
} ib_duck_config;

typedef struct {
    ib_function desc;
    ib_duck_config *config;
    ib_registry *registry;
    duckdb_logical_type args[IB_MAX_DYNAMIC_ARGS], result;
    void *extra;
    duckdb_scalar_function_bind_t scalar_bind;
    duckdb_scalar_function_init_t scalar_init;
    duckdb_scalar_function_t scalar;
    duckdb_cast_function_t cast;
    duckdb_aggregate_state_size size;
    duckdb_aggregate_init_t init;
    duckdb_aggregate_update_t update;
    duckdb_aggregate_combine_t combine;
    duckdb_aggregate_finalize_t finalize;
    duckdb_aggregate_destroy_t destroy;
    duckdb_table_function_bind_t table_bind;
    duckdb_table_function_init_t table_init, table_local_init;
    duckdb_table_function_t table_scan;
} ib_duck_function;

/* The first failure wins. Enter/leave bracket every call into the extension.
   Scalar function_info points to the active invocation, aggregate to
   the definition, and table to the active scan. */
typedef struct {
    char *error;
    struct module *owner, *releasing;
} ib_duck_scope;

ib_duck_scope ib_duck_enter(char *error, const ib_duck_config *config);
ib_duck_scope ib_duck_cleanup(const ib_duck_config *config);
int32_t ib_duck_leave(ib_duck_scope previous);
void ib_duck_error(const char *message);
bool ib_duck_failed(void);

#include "types.h"
#include "vectors.h"

int32_t ib_duck_aggregate_prepare(ib_duck_function *fn);
void ib_duck_table_prepare(ib_duck_function *fn);
duckdb_client_context ib_duck_client_context(duckdb_connection con, ib_duck_config *config);
ib_duck_config *ib_duck_loading_config(duckdb_connection con);
ib_duck_config *ib_duck_context_config(duckdb_client_context ctx);
void ib_duck_config_api(duckdb_ext_api_v1 *api);
void ib_duck_config_close(ib_duck_config *config);
void ib_duck_config_functions(ib_duck_config *config, ib_function *out);
ib_duck_function *ib_duck_copy_table(duckdb_table_function table);
void ib_duck_release_table(ib_duck_function *fn);
const ib_host *ib_duck_host(duckdb_connection con);
void ib_duck_executed(const ib_host *host);
bool ib_duck_alias_command(duckdb_connection con, const char *sql);
duckdb_error_data ib_duck_error_data(duckdb_error_type type, const char *message);
void ib_duck_arrow_api(duckdb_ext_api_v1 *api);
void ib_duck_query_api(duckdb_ext_api_v1 *api);
void ib_duck_table_api(duckdb_ext_api_v1 *api);

#endif
