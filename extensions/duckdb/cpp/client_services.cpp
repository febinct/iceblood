#include "client_services.hpp"
#include "config_services.hpp"
#include "types.hpp"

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
    virtual void *http() { throw std::runtime_error("C++ extension HTTP requests are unavailable"); }
    virtual void *logger() const {
        if (client) return at<std::shared_ptr<void>>(client, module.version == "v2.0.0" ? 64 : 88).get();
        auto *log = database_logger(module);
        if (!log) throw std::runtime_error("C++ extension database logger is unavailable");
        return log;
    }
};
}

std::shared_ptr<void> make_file_opener(Module &m, void *client) {
    return std::make_shared<FileOpener>(m, client);
}
}
