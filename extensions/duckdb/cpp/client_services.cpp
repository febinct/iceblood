#include "client_services.hpp"
#include "catalog.hpp"
#include "context.hpp"
#include "config_services.hpp"
#include "http.hpp"
#include "types.hpp"
#include <charconv>

namespace ibcpp {
namespace {
// Both package versions use the same FileOpener slots. The path argument
// changed in 2.0.1 but is opaque here: only ordinary settings are available,
// without a secret provider or per-file credential resolution.
struct FileOpener {
    void *owner;
    Module &module;
    void *client;

    FileOpener(Module &m, void *context) : owner(context ? context : m.db), module(m), client(context) {}
    virtual ~FileOpener() = default;
    virtual uint8_t setting_for_file(const std::string &key, Value &result, void *) {
        return setting(key, result);
    }
    virtual uint8_t setting(const std::string &key, Value &result) {
        return lookup_setting(module, key, result, client);
    }
    virtual void *context() { return client; }
    virtual void *database() { return module.db; }
    // Providers can be published after this opener was created.
    virtual void *http() { return http_provider(module); }
    virtual void *logger() const {
        if (client) return client_logger(module, client);
        auto *log = database_logger(module);
        if (!log) throw std::runtime_error("C++ extension database logger is unavailable");
        return log;
    }
};
}

void populate_http_params(Module &m, void *client, http::Settings &settings) {
    if (!m.db || (client && at<std::shared_ptr<void>>(client, 16).get() != m.db))
        throw std::runtime_error("HTTP client belongs to a different database");
    settings.db = m.db;
    if (client) settings.logger = at<std::shared_ptr<void>>(client, m.version == "v2.0.0" ? 64 : 88);
    // DBConfigOptions::http_proxy is not an indexed user setting. Only use
    // the database's explicit configuration, never credentials from the environment.
    auto proxy = at<std::string>(m.db, 16 + 104 + 624);
    if (proxy.empty()) return;
    if (proxy.compare(0, 7, "http://") == 0) proxy.erase(0, 7);
    uint16_t port = 80;
    auto colon = proxy.find(':');
    if (colon != std::string::npos) {
        auto end = proxy.data() + proxy.size();
        auto result = std::from_chars(proxy.data() + colon + 1, end, port);
        if (result.ec != std::errc{} || result.ptr != end || !port)
            throw std::runtime_error("invalid HTTP proxy port");
        proxy.resize(colon);
    }
    if (proxy.empty() || proxy.find_first_of("/@?#\\ \t\r\n") != std::string::npos ||
        proxy.find('\0') != std::string::npos)
        throw std::runtime_error("invalid HTTP proxy host");
    settings.proxy = std::move(proxy);
    settings.proxy_port = port;
    Value value;
    if (lookup_setting(m, "http_proxy_username", value) != 3 && !value.is_null) settings.proxy_user = value.bytes();
    if (lookup_setting(m, "http_proxy_password", value) != 3 && !value.is_null) settings.proxy_password = value.bytes();
}

std::shared_ptr<void> make_file_opener(Module &m, void *client) {
    return std::make_shared<FileOpener>(m, client);
}
}

namespace duckdb {
using ibcpp::at;

DatabaseInstance &DatabaseInstance::GetDatabase(ClientContext &client) {
    auto &db = at<std::shared_ptr<DatabaseInstance>>(&client, 16);
    if (!db) throw std::runtime_error("missing extension client database");
    return *db;
}
const DatabaseInstance &DatabaseInstance::GetDatabase(const ClientContext &client) {
    return GetDatabase(const_cast<ClientContext &>(client));
}

DatabaseManager &DatabaseInstance::GetDatabaseManager() {
    auto &m = ibcpp::connection_module(this);
    return *at<DatabaseManager *>(this, m.version == "v2.0.0" ? 1656 : 1712);
}

uint8_t DatabaseInstance::TryGetCurrentSetting(const Identifier &key, Value &result) const {
    auto &m = ibcpp::connection_module(const_cast<DatabaseInstance *>(this));
    return ibcpp::lookup_setting(m, at<std::string>(&key), at<ibcpp::Value>(&result));
}

ClientData &ClientData::Get(ClientContext &client) {
    auto &m = ibcpp::connection_module(&DatabaseInstance::GetDatabase(client));
    return *at<ClientData *>(&client, m.version == "v2.0.0" ? 552 : 576);
}
const ClientData &ClientData::Get(const ClientContext &client) {
    return Get(const_cast<ClientContext &>(client));
}

ClientConfig &ClientConfig::GetConfig(ClientContext &client) {
    auto &m = ibcpp::connection_module(&DatabaseInstance::GetDatabase(client));
    return at<ClientConfig>(&client, m.version == "v2.0.0" ? 80 : 104);
}
const ClientConfig &ClientConfig::GetConfig(const ClientContext &client) {
    return GetConfig(const_cast<ClientContext &>(client));
}
}
