#pragma once
#include "iceblood_extension.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ibcpp {
struct Module;
struct Libraries;
struct SessionSettings;
struct Function {
    Module *module = nullptr;
    std::string name, descriptor_name;
    std::vector<uint64_t> args;
    ib_function desc{}; // registration sets kind, result, flags and callbacks
    std::shared_ptr<const void> definition;
    std::vector<const char *> names;
    std::vector<const void *> defaults;
    std::vector<const void *> declared; // Parameter types retained by the definition.
    std::shared_ptr<void> data; // callback-specific retained objects
    ib_table_with_options table{}; // Module::add assigns table.base.user and desc.user
};
struct Module {
    ib_extension_with_types api{};
    std::string name, version, path, package_version;
    bool loading_dependency = false;
    // Every package must outlive the shared catalog and its callback objects.
    std::shared_ptr<Libraries> libraries;
    std::shared_ptr<void> files;
    std::shared_ptr<void> catalog;
    void *db = nullptr;
    // Destroy callback state before the catalog and package mappings.
    std::shared_ptr<void> macro_state, pragma_state, copy_state, secret_state;
    std::vector<std::shared_ptr<void>> operators;
    std::shared_ptr<void> planning_state, storage_state, syntax_state, cast_state;
    std::vector<std::shared_ptr<void>> fields;
    std::shared_ptr<SessionSettings> session_settings;
    std::vector<ib_nested_type> shapes;
    std::vector<std::unique_ptr<Function>> functions;
    std::vector<ib_function> descriptors;
    std::vector<size_t> dependency_types; // Registered prefix per C dependency function.
    uint64_t shape(uint64_t kind, const std::vector<std::pair<std::string, uint64_t>> &fields);
    void add(std::unique_ptr<Function> fn);
    void skip(const std::string &name, const std::string &reason);
};

void load_catalog(Module &, void (*entry)(void *));
void publish(Module &, uint8_t kind, const std::string &name,
             const std::vector<std::shared_ptr<const void>> &overloads);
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
