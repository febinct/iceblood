#pragma once
#include "abi.hpp"

namespace ibcpp {
inline constexpr uint8_t any_id = 3;
// One intrusive reference. Ownership can pass in either direction across
// the ABI, including when a callback replaces a vector's logical type.
struct TypeInfo;
struct LogicalType {
    TypeInfo *info;
    LogicalType();
    explicit LogicalType(TypeInfo *owned) : info(owned) {}
    LogicalType(const LogicalType &);
    LogicalType &operator=(LogicalType);
    bool operator==(const LogicalType &other) const;
    ~LogicalType();

    uint8_t id() const;
    uint8_t physical() const;
    const std::string &alias() const;
    bool has_extension() const;
    void set_alias(std::string);
    const std::string &crs() const;
    size_t child_count() const;
    LogicalType child() const; // list element or map entry
    LogicalType child(size_t index) const; // struct field
};

struct Value {
    LogicalType type;
    bool is_null = true;
    ib_wide data{};
    std::shared_ptr<void> info{};

    const std::string &bytes() const;
    const std::vector<Value> &children() const;
    void set_bytes(std::string);
    void set_children(std::vector<Value>);
};
static_assert(sizeof(LogicalType) == 8 && sizeof(Value) == 48);
static_assert(offsetof(Value, data) == 16 && offsetof(Value, info) == 32);

uint8_t logical_id(const void *logical);
bool is_any(const LogicalType &);
uint8_t physical_type(uint64_t ib);
LogicalType pointer_type();
LogicalType type_type();
LogicalType make_type(const Module &, uint64_t ib);
LogicalType copy_type(const void *logical);
Value make_value(const LogicalType &, const ib_vector &, uint64_t row = 0);
Value make_value(const Module &, const ib_vector &, uint64_t row = 0);
Value copy_value(const void *value);
}
