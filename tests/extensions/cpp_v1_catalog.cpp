// A stable C entry point with a 2.0.1 C++ registration shim. The worker
// owns the database, the package owns the scalar and its captured state.
#include "cpp_fixture.cpp"
#define DUCKDB_BUILD_STATIC_EXTENSION
#include <duckdb_extension.h>

namespace {
struct Database {
    std::shared_ptr<void> instance;
};
struct Wrapper {
    std::shared_ptr<Database> database;
};
}

extern "C" DUCKDB_CAPI_ENTRY_VISIBILITY bool semantic_views_init_c_api(
    duckdb_extension_info info, duckdb_extension_access *access) {
    auto api = static_cast<const duckdb_ext_api_v1 *>(access->get_api(info, "v1.5.6"));
    if (!api || std::strcmp(api->duckdb_library_version(), "v2.0.1")) return false;
    auto db = *access->get_database(info);
    if (!db || !db->internal_ptr) return false;
    auto database = static_cast<Wrapper *>(db->internal_ptr)->database;
    if (!database || !database->instance) return false;
    auto mode = std::getenv("ICEBLOOD_TEST_V1_REGISTRATION");
    if (mode && !std::strcmp(mode, "empty")) return true;
    duckdb_connection con = nullptr;
    if (api->duckdb_connect(db, &con) != DuckDBSuccess) return false;
    auto result = api->duckdb_query(con, "create table v1_catalog as select 40::bigint as n", nullptr);
    api->duckdb_disconnect(&con);
    if (result != DuckDBSuccess) return false;

    auto instance = database->instance.get();
    Schema schema(&instance);
    auto fn = std::make_shared<Scalar>();
    fn->execute = [delta = std::make_shared<State>(2)](Chunk &in, ExpressionState &, Vector &out) {
        for (Index i = 0; i < in.count; ++i) out.get<Number>(i) = in.columns[0].get<Number>(i) + delta->n;
    };
    schema.add(26, "v1_catalog_shift", std::move(fn));
    if (mode && !std::strcmp(mode, "fail")) {
        access->set_error(info, "rejected after catalog registration");
        return false;
    }
    return true;
}
