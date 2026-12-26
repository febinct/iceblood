#include "loaded.hpp"
#include <algorithm>
#include <filesystem>

namespace ibcpp {
static_assert(sizeof(Extensions) == 144 && offsetof(Extensions, loaded) == 56);
static_assert(sizeof(ExtensionInfo) == 168 && offsetof(ExtensionInfo, is_loaded) == 112);
static_assert(offsetof(ExtensionInfo, install_info) == 120 && offsetof(ExtensionInfo, load_info) == 128);
static_assert(offsetof(ExtensionInfo, file_path) == 136);
static_assert(sizeof(ExtensionInstallInfo) == 208 && offsetof(ExtensionInstallInfo, version) == 72);

namespace {
unsigned char fold(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

// GetExtensionInfo resolves built-in aliases before probing the map.
// Both supported versions use the aliases in main/extension/extension_alias.cpp.
std::string key(std::string name) {
    std::transform(name.begin(), name.end(), name.begin(), fold);
    if (name == "http" || name == "https" || name == "s3") return "httpfs";
    if (name == "md") return "motherduck";
    if (name == "mysql" || name == "odbc" || name == "postgres") return name + "_scanner";
    if (name == "sqlite" || name == "sqlite3") return "sqlite_scanner";
    if (name == "uc_catalog") return "unity_catalog";
    return name;
}
}

size_t IdentifierHash::operator()(const std::string &name) const {
    uint32_t h = 0;
    for (unsigned char c : name) {
        h = (h + fold(c)) * 1025u;
        h ^= h >> 6;
    }
    h *= 9u;
    return (h ^ (h >> 11)) * 32769u;
}

bool IdentifierEqual::operator()(const std::string &a, const std::string &b) const {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](char x, char y) { return fold(x) == fold(y); });
}

Extensions::Extensions(void *database, const Module &module) : db(database) {
    auto info = std::make_shared<ExtensionInfo>();
    info->orig_ext_name = key(module.name);
    loaded.emplace(info->orig_ext_name, info);
}

std::shared_ptr<ExtensionInfo> Extensions::current(const Module &module) {
    std::lock_guard<std::mutex> guard(lock);
    return loaded.at(key(module.name));
}

void Extensions::finish(const Module &module, const std::string &description) {
    auto info = current(module);
    auto install = std::make_unique<ExtensionInstallInfo>();
    install->full_path = module.path;
    install->version = module.package_version;
    if (module.version == "v2.0.1" && !module.path.empty())
        info->file_path = std::filesystem::weakly_canonical(std::filesystem::absolute(module.path));
    if (!description.empty()) info->load_info = std::make_unique<ExtensionLoadedInfo>(ExtensionLoadedInfo{description});
    info->install_info = std::move(install);
    info->is_loaded = true;
}
}
