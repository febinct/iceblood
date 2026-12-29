#pragma once
#include "abi.hpp"
#include <deque>

namespace ibcpp {
inline constexpr uint8_t any_id = 3, type_id = 6;
inline constexpr uint8_t template_id = 5, timetz_id = 34, time_ns_id = 35, bit_id = 36, bignum_id = 39;
inline constexpr uint8_t sqlnull_id = 1, enum_id = 104, union_id = 107, array_id = 108,
                         variant_id = 109, tuple_id = 110;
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
    bool accepts_storage(const LogicalType &source) const;
    void set_alias(std::string);
    const std::string &crs() const;
    size_t child_count() const;
    LogicalType child() const; // list/array element or map entry
    LogicalType child(size_t index) const; // struct field
    uint32_t array_size() const;
    uint32_t enum_size() const;
    std::string enum_label(uint32_t index) const;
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
bool is_lambda(const LogicalType &);
LogicalType lambda_type();
bool has_any(const LogicalType &);
bool has_template(const LogicalType &);
using TemplateTypes = std::map<std::string, LogicalType>;
void bind_templates(TemplateTypes &, const LogicalType &pattern, const LogicalType &actual);
LogicalType apply_templates(const TemplateTypes &, const LogicalType &);
LogicalType bind_any(const LogicalType &declared, const LogicalType &concrete);
LogicalType parameter_target(const LogicalType &);
uint64_t parameter_type(Module &, const LogicalType &, bool table);
LogicalType specialize_parameter(const Module &, const LogicalType &, const ib_call &, size_t index);
uint64_t table_parameter_type(Module &, const LogicalType &);
Value make_table_value(const LogicalType &, const ib_vector &, std::deque<std::string> &buffers);
void validate_union(const std::vector<Value> &);
void describe_result(ib_call &, const LogicalType &, const char *field = "result");
void verify_result(const Module &, const ib_call &, const LogicalType &);
uint8_t physical_type(uint64_t ib);
LogicalType pointer_type();
LogicalType unbound_decimal_type();
LogicalType unknown_type();
LogicalType sqlnull_type();
LogicalType type_type();
std::string bit_text(const char *, size_t);
std::string type_name(const std::string &encoded);
LogicalType make_type(const Module &, uint64_t ib);
LogicalType copy_type(const void *logical);
Value make_value(const LogicalType &, const ib_vector &, uint64_t row = 0);
Value make_value(const Module &, const ib_vector &, uint64_t row = 0);
Value copy_value(const void *value);
}
