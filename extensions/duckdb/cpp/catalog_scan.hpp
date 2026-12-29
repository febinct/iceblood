#pragma once
#include "table_callbacks.hpp"
#include <array>

namespace ibcpp::tables {
// Both bind data and global state have deleting virtual destructors.
struct State {
    virtual ~State() = default;
};
}

namespace duckdb {
struct TableCatalogEntry;
struct FunctionData : ibcpp::tables::State {
    virtual std::unique_ptr<FunctionData> Copy() const = 0;
    virtual bool Equals(const FunctionData &) const = 0;
    virtual bool SupportStatementCache() const = 0;
};

// GetScanFunction returns the declaration by value. Its SimpleFunction
// signature is empty because the table entry supplies an already bound scan.
struct TableFunction {
    virtual ~TableFunction() = default;
    std::string name = "iceblood_scan", extra;
    ibcpp::tables::Names path{"system", "main", name};
    std::string empty;
    std::vector<std::array<uint8_t, 64>> parameters;
    std::shared_ptr<void> kwargs;
    ibcpp::LogicalType result;

    using Expressions = std::vector<std::unique_ptr<void, ibcpp::Destroy>>;
    void *binding[3]{};
    ibcpp::tables::Global init_global = nullptr;
    void *init_local = nullptr;
    ibcpp::tables::Scan function = nullptr;
    void *before_pushdown[7]{};
    void (*pushdown_complex_filter)(void *, const void *, FunctionData *, Expressions &) = nullptr;
    void *before_entry[6]{};
    TableCatalogEntry *(*get_table_entry)(const FunctionData *) = nullptr;
    void *other[13]{};
    bool verify_serialization = false, projection_pushdown = true, filter_pushdown = false;
    bool filter_prune = false, sampling_pushdown = false, late_materialization = false;
    int return_type = 0;
    uint8_t call_return_type = 0;
    std::shared_ptr<void> info;
    uint8_t order = 0;
    int initialization = 0;
    uint8_t parallelism = 2; // FORCE_SINGLE_THREADED
};
static_assert(sizeof(TableFunction) == 496);
}

namespace ibcpp {
duckdb::TableFunction bind_catalog_scan(std::shared_ptr<duckdb::TableCatalogEntry> entry, std::shared_ptr<void> owner,
                                        std::string database, std::string schema, std::string identity,
                                        std::string source, tables::Names names,
                                        std::unique_ptr<duckdb::FunctionData> &bind);
}
