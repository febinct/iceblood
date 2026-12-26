// A stable C alias delegates registration to a separate local package.
#define DUCKDB_EXTENSION_NAME duck_alias_v1
#include <duckdb_extension.h>

static bool install_only;

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    if (duckdb_query(con, "INSTALL duck_query_v1 FROM community;", NULL) != DuckDBSuccess) {
        access->set_error(info, "alias dependency unavailable");
        return false;
    }
    if (install_only) return true;
    if (duckdb_query(con, "LOAD duck_query_v1_extra", NULL) == DuckDBSuccess ||
        duckdb_query(con, "LOAD duck_query_v1; LOAD unknown_package", NULL) == DuckDBSuccess) {
        access->set_error(info, "accepted a different package or extra statements");
        return false;
    }
    return duckdb_query(con, " load\tDUCK_QUERY_V1  ;\n", NULL) == DuckDBSuccess;
}

DUCKDB_CAPI_ENTRY_VISIBILITY bool duck_install_v1_init_c_api(duckdb_extension_info info,
                                                           struct duckdb_extension_access *access) {
    install_only = true;
    return duck_alias_v1_init_c_api(info, access);
}
