// The standalone adapter must reject private factory access even when
// the package consumes the exception. The C++ worker supplies its own
// database and a client active only during the lookup.
#define DUCKDB_EXTENSION_NAME duck_factory
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#include <duckdb_extension_v2.h>
#include <functional>

DUCKDB_EXTENSION_EXTERN

namespace {
struct Database;
struct Client;
struct Factory {
    virtual ~Factory() = default;
    virtual Database &GetDatabase() = 0;
    virtual Client *TryGetClientContext() = 0;
    virtual void WithTransaction(const std::function<void(Client &)> &) = 0;
};

#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) return; } while (0)
void checked(duckdb_v2_scalar_function_exec_info_handle info, duckdb_v2_context_handle ctx,
             duckdb_v2_error_info_handle *err) {
    duckdb_v2_factory_handle handle;
    CALL(context_get_factory, ctx, &handle);
    auto &factory = *reinterpret_cast<Factory *>(handle);
    bool visited = false;
    if (factory.TryGetClientContext()) return;
    factory.WithTransaction([&](Client &client) {
        auto *db = *reinterpret_cast<Database **>(reinterpret_cast<char *>(&client) + 16);
        visited = factory.TryGetClientContext() == &client && db == &factory.GetDatabase() &&
                  *reinterpret_cast<void **>(reinterpret_cast<char *>(db) + 96);
    });

    duckdb_v2_config_handle config;
    duckdb_v2_value_handle value;
    DUCKDB_V2_SETTING_SCOPE source;
    bool persistent;
    duckdb_v2_str policy{"allow_persistent_secrets", 24};
    CALL(context_get_config, ctx, &config);
    CALL(config_get_option_value, config, &policy, &value, &source);
    CALL(value_get_bool, value, &persistent);
    duckdb_v2_value_destroy(&value);

    duckdb_v2_vector_handle out;
    idx_t count;
    CALL(scalar_function_exec_get_result, info, &out);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, out, count);
    CALL(value_create_bool, handle, visited && !persistent && source == DUCKDB_V2_SETTING_SCOPE_GLOBAL, &value);
    for (idx_t i = 0; i < count; ++i) CALL(vector_set_value, out, i, value);
    duckdb_v2_value_destroy(&value);
}
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, duckdb_v2_context_handle ctx,
                            duckdb_v2_error_info_handle *err) {
    duckdb_v2_factory_handle handle = nullptr;
    if (duckdb_v2_context_get_factory(ctx, &handle, err)) return;
    try {
        auto &factory = *reinterpret_cast<Factory *>(handle);
        factory.GetDatabase();
        auto *loading = factory.TryGetClientContext();
        if (!loading) return;
        bool shared = false;
        factory.WithTransaction([&](Client &client) { shared = loading == &client; });
        if (!shared) return;
    } catch (...) {
        return;
    }

    duckdb_v2_scalar_function_handle scalar;
    duckdb_v2_function_signature_handle sig;
    duckdb_v2_logical_type_handle type;
    duckdb_v2_str name{"factory_checked", 15};
    CALL(factory_create_type_from_id, handle, DUCKDB_V2_LOGICAL_TYPE_ID_BOOLEAN, nullptr, nullptr, 0, &type);
    CALL(scalar_function_create, handle, &scalar);
    CALL(scalar_function_set_name, scalar, &name);
    CALL(scalar_function_get_signature, scalar, &sig);
    CALL(function_signature_set_return_type, sig, type);
    CALL(scalar_function_set_exec_callback, scalar, checked);
    CALL(extension_register_scalar_function, extension, scalar);
    duckdb_v2_scalar_function_destroy(&scalar);
    duckdb_v2_logical_type_destroy(&type);
}
