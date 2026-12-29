#pragma once
#include "iceblood_extension.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ibcpp {
struct PGQSession;
struct Module;
struct Libraries;
struct SessionSettings;
inline uint8_t argument_flags(const ib_call &call, size_t i) {
    auto *tail = reinterpret_cast<const ib_call_with_arguments &>(call).tail;
    if (!tail || i < 64 || i >= call.argc) throw std::runtime_error("missing C++ argument flags");
    return tail[i - 64];
}
inline bool supplied(const ib_call &call, uint64_t mask, size_t i) {
    return i < 64 ? (mask >> i) & 1 : argument_flags(call, i) & IB_SUPPLIED;
}

struct Function {
    Module *module = nullptr;
    std::string name, descriptor_name;
    std::vector<uint64_t> args;
    ib_function desc{}; // registration sets kind, result, flags and callbacks
    std::shared_ptr<const void> definition;
    std::vector<const char *> names;
    std::vector<const void *> defaults;
    std::vector<std::shared_ptr<const void>> converted_defaults;
    std::vector<const void *> declared; // Parameter types retained by the definition.
    std::shared_ptr<void> data; // callback-specific retained objects
    ib_table_with_options table{}; // Module::add assigns table.base.user and desc.user
    std::vector<uint8_t> tail;
    uint64_t keyword_type = 0;
    std::shared_ptr<ib_wide_parameters> wide;

    bool optional(size_t i) const {
        return i < 64 ? (table.base.optional >> i) & 1 : tail.at(i - 64) & IB_OPTIONAL;
    }
    bool option(size_t i) const {
        return i < 64 ? (table.options >> i) & 1 : tail.at(i - 64) & IB_OPTION;
    }
    bool has_options() const {
        return table.options || std::any_of(tail.begin(), tail.end(), [](auto f) { return f & IB_OPTION; });
    }
    bool has_optional() const {
        return table.base.optional || std::any_of(tail.begin(), tail.end(), [](auto f) { return f & IB_OPTIONAL; });
    }
    void parameter_flags(size_t i, bool optional, bool option) {
        if (i >= 64) {
            tail.push_back((optional ? IB_OPTIONAL : 0) | (option ? IB_OPTION : 0));
            return;
        }
        if (optional) table.base.optional |= UINT64_C(1) << i;
        if (option) table.options |= UINT64_C(1) << i;
    }
};
// A parent can ALTER a dependency's overload set or append to it in
// place. Track definitions by shared ownership, without extending their
// lifetime or mistaking a recycled address for the old registration.
using DefinitionOwners = std::map<std::weak_ptr<const void>, std::string, std::owner_less<>>;
struct Module {
    ib_extension_with_types api{};
    std::string name, version, path, package_version;
    bool loading_dependency = false, standalone_cpp = false;
    // Every package must outlive the shared catalog and its callback objects.
    std::shared_ptr<Libraries> libraries;
    std::shared_ptr<void> files;
    std::shared_ptr<void> catalog;
    void *db = nullptr;
    // Destroy callback state before the catalog and package mappings.
    std::shared_ptr<void> macro_state, pragma_state, copy_state, secret_state;
    std::shared_ptr<void> profile_state;
    std::shared_ptr<PGQSession> pgq_vertices;
    std::shared_ptr<void> physical_state;
    std::vector<std::shared_ptr<void>> operators;
    std::shared_ptr<void> planning_state, storage_state, syntax_state, cast_state;
    std::vector<std::shared_ptr<void>> fields;
    std::shared_ptr<SessionSettings> session_settings;
    std::vector<ib_nested_type> shapes;
    std::vector<std::unique_ptr<Function>> functions;
    std::vector<ib_function> descriptors;
    DefinitionOwners copy_owners;
    std::map<std::string, std::string> setting_owners;
    const std::string *publishing = nullptr;
    const std::string &owner() const { return publishing ? *publishing : name; }
    const std::string &owner(const DefinitionOwners &owners, const std::shared_ptr<const void> &definition) const {
        auto it = owners.find(definition);
        return it == owners.end() ? owner() : it->second;
    }
    std::vector<size_t> dependency_types; // Registered prefix per C dependency function.
    uint64_t shape(uint64_t kind, const std::vector<std::pair<std::string, uint64_t>> &fields);
    void add(std::unique_ptr<Function> fn);
    void skip(const std::string &name, const std::string &reason);
};

struct RegistrationOwner {
    Module &module;
    const std::string *previous;
    RegistrationOwner(Module &m, const std::string &owner) : module(m), previous(m.publishing) {
        if (!owner.empty()) m.publishing = &owner;
    }
    ~RegistrationOwner() { module.publishing = previous; }
};

void load_catalog(Module &, void (*entry)(void *));
void publish(Module &, uint8_t kind, const std::string &name,
             const std::vector<std::shared_ptr<const void>> &overloads, const DefinitionOwners &owners = {});
uint64_t read_type(Module &, const void *logical);
void register_scalar(Module &, Function &, const void *raw);
void register_table(Module &, Function &, const void *raw);
void register_aggregate(Module &, Function &, const void *raw);

template<class T> T &at(void *p, size_t offset = 0) {
    return *reinterpret_cast<T *>(static_cast<unsigned char *>(p) + offset);
}
template<class T> const T &at(const void *p, size_t offset = 0) {
    return *reinterpret_cast<const T *>(static_cast<const unsigned char *>(p) + offset);
}
// The second Itanium virtual destructor entry destroys and deallocates
// the extension-owned state in the same library that allocated it.
struct Destroy {
    template<class T> void operator()(T *p) const noexcept {
        at<void (*)(T *)>(at<void *>(p), sizeof(void *))(p);
    }
};
template<class F> int32_t guarded(ib_call *call, F &&run) noexcept {
    try {
        run();
        return 1;
    } catch (const std::exception &e) {
        std::snprintf(call->error, IB_ERROR_SIZE, "%s", e.what());
    } catch (...) {
        std::snprintf(call->error, IB_ERROR_SIZE, "unknown C++ extension exception");
    }
    return 0;
}
}
