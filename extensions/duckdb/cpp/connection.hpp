#pragma once
#include "types.hpp"

namespace ibcpp {
// The response owns the columns, strings and shape descriptors.
class Query {
    struct Response {
        ib_query_result result{};
        ~Response() { if (result.release) result.release(result.owner); }
    } response;
    Module schema;
    void read_schema();
public:
    explicit Query(const std::string &sql, bool read_only = false);
    Query(const std::string &sql, const std::vector<Value> &arguments, bool describe);
    Query(const Query &) = delete;
    Query &operator=(const Query &) = delete;
    std::vector<std::string> names;
    std::vector<LogicalType> types;
    const ib_query_result &data() const { return response.result; }
    uint64_t count() const { return data().count; }
    Value value(uint64_t column, uint64_t row) const;
    void *chunk(uint64_t offset, uint64_t count) const;
};
}

namespace duckdb {
struct DatabaseInstance;
// Wrap only the existing worker database. A standalone database would
// require its own engine, catalog and transaction manager.
struct DuckDB {
    std::shared_ptr<DatabaseInstance> instance;
    __attribute__((visibility("default"))) explicit DuckDB(DatabaseInstance &);
    __attribute__((visibility("default"))) ~DuckDB();
    __attribute__((visibility("default"))) bool ExtensionIsLoaded(const std::string &);
    __attribute__((visibility("default"))) uint64_t NumberOfThreads();
    __attribute__((visibility("default"))) static uint64_t StandardVectorSize();
};
struct SecretType;
struct CreateSecretFunction;
struct MetricInfo;
struct ExtensionLoader {
    DatabaseInstance *db;
    __attribute__((visibility("default"))) DatabaseInstance &GetDatabaseInstance() const;
    __attribute__((visibility("default"))) void RegisterMetric(MetricInfo);
    __attribute__((visibility("default"))) void RegisterSecretType(SecretType);
    __attribute__((visibility("default"))) void RegisterFunction(CreateSecretFunction);
};
}
