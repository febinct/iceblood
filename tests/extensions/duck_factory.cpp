// A C v2 entry point can be compiled with private engine code. Its factory
// access must fail initialization even when the package consumes the error.
#define DUCKDB_EXTENSION_NAME duck_factory
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#include <duckdb_extension_v2.h>

DUCKDB_EXTENSION_EXTERN

namespace {
struct Database;
struct Factory {
    virtual ~Factory() = default;
    virtual Database &GetDatabase() = 0;
};
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle, duckdb_v2_context_handle ctx,
                            duckdb_v2_error_info_handle *err) {
    duckdb_v2_factory_handle handle = nullptr;
    if (duckdb_v2_context_get_factory(ctx, &handle, err)) return;
    try {
        reinterpret_cast<Factory *>(handle)->GetDatabase();
    } catch (...) {
        return;
    }
}
