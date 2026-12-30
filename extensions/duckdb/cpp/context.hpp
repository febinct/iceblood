#pragma once
#include "abi.hpp"

namespace ibcpp {
struct LogicalType;
struct Value;
std::unique_ptr<void, Destroy> make_constant_expression(const Module &m, const Value &value, const std::string &name);
const LogicalType &expression_type(const void *);
const Value *constant_value(const void *);
uint64_t reference_index(const void *);
// A concrete parameter retains its declaration, including aliases. ANY
// takes its type from the current call, never a preceding invocation.
LogicalType argument_type(const Module &, const Function &, size_t index, const ib_call &call = {});
LogicalType result_type(const Module &, const Function &);

struct Allocator {
    uint8_t *(*allocate)(void *, uint64_t);
    void (*free)(void *, uint8_t *, uint64_t);
    uint8_t *(*reallocate)(void *, uint8_t *, uint64_t, uint64_t);
    void *private_data;
};
Allocator *allocator();
std::unique_ptr<void, Destroy> filter_column(const Module &, LogicalType, uint64_t, const std::string &, uint64_t);
std::unique_ptr<void, Destroy> filter_constant(const Module &, const Value &, uint64_t);
std::unique_ptr<void, Destroy> make_column_ref(const Module &, LogicalType, uint64_t, const std::string &name);

// A connection, the manager and shared_from_this() must all refer to the
// same control block. The optional parent is borrowed during creation.
std::shared_ptr<void> make_connection_client(Module &, uint64_t &id, bool internal = false, void *parent = nullptr);
void close_connection_client(void *) noexcept;
uint64_t connection_id(const Module &, const void *client);
void *client_logger(const Module &, const void *client);

class Context {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    enum class Role { query, connection, bind, profile };
    explicit Context(Module &, Role = Role::query);
    void fail(const char *message) noexcept;
    ~Context();
    void *client();
    void *execution();
    void register_state(const std::string &key, std::shared_ptr<void> state);
};

// The callback owner constructs and destroys the bound function in place
// and retains ownership of both the bind data and the local state.
class Expression : public Context {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    Expression(Module &, Function &);
    Expression(Module &, Function &, const ib_call &, Role = Role::query);
    ~Expression();
    void *state();
    void *expr();
    void *bound_function();
    std::vector<void *> &children();
    bool arguments_unchanged() const;
    bool accept_removed_constants(size_t remaining);
    bool arguments_unchanged(const std::vector<void *> &) const;
    void cast_argument(size_t, const LogicalType &, Value (*convert)(const Value &, const LogicalType &));
    void set_bind_info(void *);
    void set_local_state(void *);
};
}
