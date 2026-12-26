#pragma once
#include "types.hpp"
#include <atomic>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace ibcpp {
// A package's DBConfig::AddExtensionOption owns the keys and values in this
// map. The adapter iterates the entries without recomputing Identifier hashes.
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
    std::unordered_map<std::string, Option> parameters;
    std::atomic<uint64_t> version{0};
    ib_wide uuid{};

    void disable_loading(Module &);
};
static_assert(sizeof(Option) == 144 && offsetof(Option, index) == 104 && offsetof(Option, info) == 128);
static_assert(sizeof(Settings) == 152 && offsetof(Settings, parameters) == 72);

struct DisabledLogger {
    explicit DisabledLogger(void *manager = nullptr) : manager(manager) {}
    virtual ~DisabledLogger() = default;
    virtual bool enabled(const char *, uint8_t) { return false; }
    virtual void flush() {}
    virtual bool thread_safe() { return true; }
    virtual bool configurable() { return false; }
    virtual void configure(void *) { throw std::runtime_error("cannot configure extension logging"); }
    virtual const void *config() const { throw std::runtime_error("extension logging is disabled"); }
    virtual void write(const char *, uint8_t, const char *) {}
    void *manager;
};

std::shared_ptr<void> make_config_services(Module &);
void check_config_services(Module &, void *services);
void *database_logger(Module &);
void *http_provider(Module &);
// SettingScope values GLOBAL (0), LOCAL (1) or INVALID (3).
uint8_t lookup_setting(Module &, const std::string &, Value &, void *client = nullptr);
}
