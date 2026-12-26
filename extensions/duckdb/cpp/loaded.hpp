#pragma once
#include "abi.hpp"
#include <atomic>
#include <mutex>
#include <unordered_map>

namespace ibcpp {
struct ExtensionInstallInfo {
    uint8_t mode = 4; // NOT_INSTALLED for direct loads
    std::string full_path, repository_url, version, etag;
    uint8_t repository_type = 0;
    std::string repository_name, signature_key_fingerprint;
};
struct ExtensionLoadedInfo {
    std::string description;
};
struct ExtensionInfo {
    std::string orig_ext_name, alias;
    std::mutex lock;
    std::atomic<bool> is_loaded{false};
    std::unique_ptr<ExtensionInstallInfo> install_info;
    std::unique_ptr<ExtensionLoadedInfo> load_info;
    std::string file_path; // 2.0.0 sees only the preceding fields
};

// The package can add its own statically linked extensions to this map.
// Keep the hash potentially throwing so libstdc++ caches it in each node.
struct IdentifierHash {
    size_t operator()(const std::string &) const;
};
struct IdentifierEqual {
    bool operator()(const std::string &, const std::string &) const;
};
struct Extensions {
    void *db;
    std::mutex lock;
    std::unordered_map<std::string, std::shared_ptr<ExtensionInfo>, IdentifierHash, IdentifierEqual> loaded;
    std::string prefix;

    static std::string key(std::string name);
    Extensions(void *database, const Module &);
    bool is_loaded(const std::string &name);
    std::shared_ptr<ExtensionInfo> current(const Module &);
    // The caller holds the current entry's lock from entry point through finish.
    void finish(const Module &, const std::string &description);
};
}
