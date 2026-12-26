// Direct-load metadata shared with a package's ExtensionManager.
#include "loaded.hpp"
#include <cassert>
#include <filesystem>

using namespace ibcpp;

namespace {
void check(bool patch) {
    Module module;
    module.name = patch ? "Meta_Test" : "sqlite3";
    module.version = patch ? "v2.0.1" : "v2.0.0";
    module.package_version = "v0.8.3";
    module.path = "./test/../" + module.name + ".duckdb_extension";
    Extensions manager(&module, module);
    assert(at<void *>(&manager) == &module);
    auto &loaded = at<decltype(manager.loaded)>(&manager, 56);
    auto name = patch ? "META_test" : "SQLite_Scanner";
    assert(loaded.hash_function()(name) == (patch ? 969128784u : 1680172839u));
    auto info = manager.current(module);
    assert(loaded.size() == 1 && loaded.at(name) == info);
    assert(at<std::string>(info.get()) == (patch ? "meta_test" : "sqlite_scanner"));
    assert(at<std::string>(info.get(), 32).empty());
    assert(!at<std::atomic<bool>>(info.get(), 112));
    assert(!at<void *>(info.get(), 120) && !at<void *>(info.get(), 128));

    // A package can load a linked extension while its own entry is pending.
    auto linked = std::make_shared<ExtensionInfo>();
    linked->orig_ext_name = "helper";
    linked->is_loaded = true;
    {
        std::lock_guard<std::mutex> guard(at<std::mutex>(info.get(), 64));
        loaded.emplace("helper", linked);
        loaded.rehash(53);
        manager.finish(module, patch ? "package description" : "");
    }
    assert(loaded.at("HELPER") == linked && !linked->install_info);
    assert(loaded.at(name) == info && at<std::atomic<bool>>(info.get(), 112));
    auto install = at<void *>(info.get(), 120);
    assert(install && at<uint8_t>(install) == 4);
    assert(at<std::string>(install, 8) == module.path);
    assert(at<std::string>(install, 40).empty());
    assert(at<std::string>(install, 72) == module.package_version);
    assert(at<std::string>(install, 176).empty());
    auto description = at<void *>(info.get(), 128);
    if (patch) {
        assert(description && at<std::string>(description) == "package description");
        assert(at<std::string>(info.get(), 136) == std::filesystem::current_path() / "Meta_Test.duckdb_extension");
    } else {
        assert(!description);
    }
}
}

int main() {
    check(false);
    check(true);
}
