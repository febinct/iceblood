#pragma once
#include "types.hpp"
#include "loaded.hpp"
#include <functional>
#include <atomic>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace ibcpp {
// A package's DBConfig::AddExtensionOption owns the keys and values in this
// map. Imported APIs and package code must agree on Identifier hashing.
struct Option {
    std::string description;
    LogicalType type;
    void (*set)() = nullptr;
    Value value;
    uint8_t scope = 0;
    std::optional<uint64_t> index;
    bool debug = false, deprecated = false, global = true, session = true;
    std::shared_ptr<void> info;
};
struct Settings {
    std::mutex lock;
    std::vector<std::pair<bool, Value>> settings;
    std::unordered_map<std::string, Option, IdentifierHash, IdentifierEqual> parameters;
    std::atomic<uint64_t> version{0};
    ib_wide uuid{};

    void disable_loading(Module &);
};
static_assert(sizeof(Option) == 144 && offsetof(Option, index) == 104 && offsetof(Option, info) == 128);
static_assert(sizeof(Settings) == 152 && offsetof(Settings, parameters) == 72);

struct HookError {
    bool set = true;
    uint8_t type = 32; // INVALID_INPUT
    std::string raw, message;
    std::unordered_map<std::string, std::string> extra;
    explicit HookError(const char *text) : raw(text), message(text) {}
};
static_assert(sizeof(HookError) == 128);
struct ParserOptions {
    uint8_t identifier_case = 0;
    bool integer_division = false;
    uint8_t regex = 0;
    uint64_t max_depth = 1000;
    void *extensions = nullptr;
    uint8_t mode = 0;
    std::shared_ptr<void> grammar;
    void *client = nullptr;
};
struct ParserOverride {
    uint8_t status;
    std::vector<std::unique_ptr<void, Destroy>> statements;
    HookError error;
};
static_assert(sizeof(ParserOptions) == 56 && offsetof(ParserOptions, grammar) == 32 && sizeof(ParserOverride) == 160);
struct ParserHook {
    void (*parse)(), (*plan)(), (*override_parser)();
    std::shared_ptr<void> info;
};
static_assert(sizeof(ParserHook) == 40);
void run_load_hooks(Module &, const std::function<void()> &);
std::vector<std::shared_ptr<void>> connection_hooks(Module &);
std::vector<std::string> extension_schemas(Module &);
// The worker runs one request at a time. Detect private query errors
// swallowed by an extension before it returned to the worker.
uint64_t private_query_attempts();
void bind_catalog_metadata(const Function &, const std::function<void()> &bind);
void add_callback(Module &, std::shared_ptr<void>);
void add_parser(Module &, ParserHook);
void add_setting(Module &, const std::string &, Option);
std::vector<std::pair<std::string, Option>> registered_settings(Module &);
bool read_option(Module &, const std::string &, Option &);
void set_option(Module &, void *client, const Option &, uint8_t scope, const Value *value,
                const std::function<void(uint8_t, const Value *)> &prepare = {});

std::shared_ptr<void> make_config_services(Module &);
void check_config_services(Module &, void *services);
void *database_logger(Module &);
void *http_provider(Module &);
// SettingScope values GLOBAL (0), LOCAL (1) or INVALID (3).
uint8_t lookup_setting(Module &, const std::string &, Value &, void *client = nullptr);
}
