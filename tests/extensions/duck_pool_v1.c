// A shim and a second component borrow the same extension access during
// initialization. Only open connections and their IDs outlive that call.
#define DUCKDB_EXTENSION_NAME duck_pool_v1
#define DUCKDB_EXTENSION_API_VERSION_MAJOR 1
#define DUCKDB_EXTENSION_API_VERSION_MINOR 5
#define DUCKDB_EXTENSION_API_VERSION_PATCH 6
#include <duckdb_extension.h>
#include <stdio.h>
#include <stdlib.h>

DUCKDB_EXTENSION_EXTERN

enum { POOL_SIZE = 16 };
typedef struct {
    duckdb_connection connections[POOL_SIZE];
    idx_t ids[POOL_SIZE];
} pool;

static void release_pool(void *data) {
    pool *p = data;
    int live = 0;
    for (int i = 0; i < POOL_SIZE; ++i) {
        duckdb_disconnect(&p->connections[i]);
        if (p->connections[i]) ++live;
    }
    free(p);
    fprintf(stderr, "v1 pool close: %d live\n", live);
}

static bool identify(duckdb_connection con, idx_t *id) {
    duckdb_client_context ctx = NULL;
    duckdb_connection_get_client_context(con, &ctx);
    if (!ctx) return false;
    *id = duckdb_client_context_get_connection_id(ctx);
    duckdb_destroy_client_context(&ctx);
    return !ctx;
}

static void bind_pool(duckdb_bind_info info) {
    pool *p = duckdb_bind_get_extra_info(info);
    duckdb_client_context ctx = NULL;
    duckdb_table_function_get_client_context(info, &ctx);
    if (!ctx) {
        duckdb_bind_set_error(info, "missing binding connection");
        return;
    }
    idx_t caller = duckdb_client_context_get_connection_id(ctx);
    duckdb_destroy_client_context(&ctx);
    for (int i = 0; i < POOL_SIZE; ++i) {
        idx_t current;
        if (!identify(p->connections[i], &current) || current != p->ids[i] || current == caller) {
            duckdb_bind_set_error(info, "invalid pool or calling connection ID");
            return;
        }
    }
    duckdb_logical_type number = duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT);
    duckdb_bind_add_result_column(info, "connection_id", number);
    duckdb_destroy_logical_type(&number);
}

static void init_pool(duckdb_init_info info) {
    bool *done = calloc(1, sizeof(*done));
    if (!done) duckdb_init_set_error(info, "out of memory");
    else duckdb_init_set_init_data(info, done, free);
}

static void scan_pool(duckdb_function_info info, duckdb_data_chunk output) {
    pool *p = duckdb_function_get_extra_info(info);
    bool *done = duckdb_function_get_init_data(info);
    if (*done) {
        duckdb_data_chunk_set_size(output, 0);
        return;
    }
    *done = true;
    uint64_t *ids = duckdb_vector_get_data(duckdb_data_chunk_get_vector(output, 0));
    for (int i = 0; i < POOL_SIZE; ++i) ids[i] = p->ids[i];
    duckdb_data_chunk_set_size(output, POOL_SIZE);
}

static bool copied_registration;

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    idx_t registration;
    if (!identify(con, &registration) || !access->get_api(info, "v1.5.6")) return false;
    duckdb_database *database = access->get_database(info);
    if (!database || !*database) return false;
    pool *p = calloc(1, sizeof(*p));
    if (!p) return false;
    for (int i = 0; i < POOL_SIZE; ++i) {
        if (duckdb_connect(*database, &p->connections[i]) != DuckDBSuccess ||
            !identify(p->connections[i], &p->ids[i]) || registration == p->ids[i]) {
            release_pool(p);
            return false;
        }
    }
    duckdb_table_function f = duckdb_create_table_function();
    duckdb_table_function_set_name(f, "stable_pool");
    duckdb_table_function_set_extra_info(f, p, release_pool);
    duckdb_table_function_set_bind(f, bind_pool);
    duckdb_table_function_set_init(f, init_pool);
    duckdb_table_function_set_function(f, scan_pool);
    struct _duckdb_connection copy;
    if (copied_registration) {
        copy = *con;
        con = &copy;
    }
    duckdb_state status = duckdb_register_table_function(con, f);
    duckdb_destroy_table_function(&f);
    return status == DuckDBSuccess;
}

// Error cases are exercised only against the adapter.
DUCKDB_CAPI_ENTRY_VISIBILITY bool copied_registration_init_c_api(duckdb_extension_info info,
                                                                struct duckdb_extension_access *access) {
    copied_registration = true;
    return duck_pool_v1_init_c_api(info, access);
}

DUCKDB_CAPI_ENTRY_VISIBILITY bool copied_info_init_c_api(duckdb_extension_info info,
                                                        struct duckdb_extension_access *access) {
    struct _duckdb_extension_info copy = *info;
    return access->get_database(&copy) != NULL;
}

DUCKDB_CAPI_ENTRY_VISIBILITY bool copied_connection_init_c_api(duckdb_extension_info info,
                                                              struct duckdb_extension_access *access) {
    DUCKDB_EXTENSION_API_INIT(info, access, "v1.5.6");
    duckdb_connection con;
    if (duckdb_connect(*access->get_database(info), &con) != DuckDBSuccess) return false;
    struct _duckdb_connection copy = *con;
    idx_t id;
    bool accepted = identify(&copy, &id);
    duckdb_disconnect(&con);
    return accepted;
}

DUCKDB_CAPI_ENTRY_VISIBILITY bool copied_disconnect_init_c_api(duckdb_extension_info info,
                                                              struct duckdb_extension_access *access) {
    DUCKDB_EXTENSION_API_INIT(info, access, "v1.5.6");
    duckdb_connection con;
    if (duckdb_connect(*access->get_database(info), &con) != DuckDBSuccess) return false;
    struct _duckdb_connection copy = *con;
    duckdb_connection other = &copy;
    duckdb_disconnect(&other);
    duckdb_disconnect(&con);
    return true;
}
