#pragma once
#include "catalog.hpp"

namespace duckdb {
struct SQLStatement {
    virtual ~SQLStatement() = default;
    virtual std::string ToString() const { return query; }
    virtual std::unique_ptr<SQLStatement> Copy() const = 0;
    uint8_t kind = 23;
    uint32_t offset = 0, length = 0;
    ibcpp::Names<uint64_t> parameters;
    bool anonymous = false;
    std::string query;
};
struct SelectStatement : SQLStatement {
    std::unique_ptr<void, ibcpp::Destroy> node;
    SelectStatement() { kind = 1; }
};
static_assert(sizeof(SQLStatement) == 120 && sizeof(SelectStatement) == 128);
}
