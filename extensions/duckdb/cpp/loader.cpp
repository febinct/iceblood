#include "catalog.hpp"
#include "connection.hpp"
#include "context.hpp"
#include "factory_services.h"
#include "runtime.hpp"
#include "secrets.hpp"
#include "settings.hpp"
#include "wire.hpp"
#include <array>
#include <deque>
#include <dlfcn.h>
#include <fstream>
#include <string_view>
#include <unordered_set>

#if !defined(__linux__) || !defined(__aarch64__) || !defined(__GLIBCXX__) || !_GLIBCXX_USE_CXX11_ABI
#error "The C++ extension adapter requires Linux ARM64 and the libstdc++ C++11 ABI"
#endif

namespace ibcpp {
// Destroy the parent first. Its static destructors can still borrow a
// dependency, even when initialization failed partway through the group.
struct Libraries {
    struct Library {
        std::string adapter_path;
        void *handle = nullptr;
        const ib_extension *adapter = nullptr;
        bool catalog_v1 = false;
    };
    std::vector<Library> loaded;
    std::deque<std::string> dependency_names; // Descriptors borrow the prefixed names.
    ~Libraries() {
        for (auto it = loaded.rbegin(); it != loaded.rend(); ++it) {
            if (it->adapter && it->adapter->close) it->adapter->close(it->adapter->user);
            if (it->handle) dlclose(it->handle);
        }
    }
};

void *package_symbol(Module &m, const char *symbol) {
    if (!m.libraries) return nullptr;
    auto &loaded = m.libraries->loaded;
    for (auto it = loaded.rbegin(); it != loaded.rend(); ++it) {
        if (!it->handle || !it->adapter_path.empty()) continue;
        if (void *address = dlsym(it->handle, symbol)) return address;
    }
    return nullptr;
}

void Module::skip(const std::string &function, const std::string &reason) {
    if (owner() != name) {
        std::fprintf(stderr, "DuckDB partial: %s (dependency of %s): %.200s: %.500s\n",
                     owner().c_str(), name.c_str(), function.c_str(), reason.c_str());
        return;
    }
    // A final overload set can contain definitions from several packages.
    bool grouped = !loading_dependency && libraries && libraries->loaded.size() > 1;
    std::fprintf(stderr, "DuckDB partial: %s%s: %.200s: %.500s\n", name.c_str(),
                 grouped ? " (dependency group)" : "", function.c_str(), reason.c_str());
}

namespace {
struct Package {
    std::string name, path, version, package_version, adapter;
    bool c_v1 = false;
};

Package metadata(std::string path) {
    Package m;
    if (path.compare(0, 5, "capi:") == 0) {
        auto split = path.find(".so=", 5);
        if (split == std::string::npos)
            throw std::runtime_error("expected capi:/path/to/adapter.so=/path/to/package.duckdb_extension");
        m.adapter = path.substr(5, split + 3 - 5);
        if (m.adapter.find('/') == std::string::npos)
            throw std::runtime_error("expected an explicit path to the C adapter");
        path.erase(0, split + 4);
    }
    constexpr std::string_view suffix = ".duckdb_extension";
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos || path.size() <= slash + 1 + suffix.size() ||
        path.compare(path.size() - suffix.size(), suffix.size(), suffix))
        throw std::runtime_error("expected an explicit path to a .duckdb_extension");
    m.name = path.substr(slash + 1, path.size() - slash - 1 - suffix.size());
    if (m.name.size() > 255 || m.name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
        throw std::runtime_error("invalid C++ extension filename");

    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open C++ extension: " + path);
    std::array<char, 256> footer{};
    input.seekg(-512, std::ios::end);
    if (!input.read(footer.data(), footer.size())) throw std::runtime_error("invalid DuckDB extension metadata");
    auto field = [&](size_t i) {
        std::string value(footer.data() + 32 * i, 32);
        while (!value.empty() && !value.back()) value.pop_back();
        return value;
    };
    m.c_v1 = !m.adapter.empty() &&
             (field(3) == "C_STRUCT" || (field(3) == "C_STRUCT_UNSTABLE" && field(5).compare(0, 3, "v1.") == 0));
    if (!m.adapter.empty() && !m.c_v1 && field(3) != "C_STRUCT_UNSTABLE")
        throw std::runtime_error("expected a DuckDB C_STRUCT_UNSTABLE dependency");
    if (field(7) != "4" || (m.adapter.empty() && !field(3).empty() && field(3) != "CPP"))
        throw std::runtime_error("not a DuckDB C++ extension");
    if (field(6) != "linux_arm64") throw std::runtime_error("unsupported DuckDB C++ platform");
    m.path = path;
    m.package_version = field(4);
    m.version = field(5);
    if (!m.c_v1 && m.version != "v2.0.1" && m.version != "v2.0.0")
        throw std::runtime_error("unsupported DuckDB C++ version");
    return m;
}

// A semicolon only separates complete package paths. Semicolons in
// directory names, as well as commas and spaces, are otherwise literal.
std::vector<Package> packages(std::string_view paths) {
    constexpr std::string_view separator = ".duckdb_extension;";
    std::vector<Package> result;
    std::unordered_set<std::string> names;
    for (;;) {
        auto end = paths.find(separator);
        auto path = paths.substr(0, end == paths.npos ? end : end + separator.size() - 1);
        auto package = metadata(std::string(path));
        if (package.c_v1 && (!result.empty() || end != paths.npos))
            throw std::runtime_error("C v1 worker requires a standalone package");
        if (!result.empty() && result.front().version != package.version)
            throw std::runtime_error("DuckDB C++ dependency version mismatch: " + package.path);
        if (!names.insert(Extensions::key(package.name)).second)
            throw std::runtime_error("duplicate DuckDB C++ extension: " + package.name);
        result.push_back(std::move(package));
        if (end == paths.npos) break;
        paths.remove_prefix(path.size() + 1);
    }
    if (result.size() > 1 && !result.back().adapter.empty()) throw std::runtime_error("expected a C++ parent extension");
    return result;
}

// semantic_views unwraps the C handle as a DatabaseWrapper. Its DuckDB
// shares the same instance as C++ connections and the extension loader.
struct DatabaseWrapper {
    std::shared_ptr<duckdb::DuckDB> database;
};
static_assert(sizeof(duckdb::DuckDB) == 16 && sizeof(DatabaseWrapper) == 16);

// A C dependency registers native Iceblood functions via its explicitly
// supplied adapter. Enter through the same manager as C++ so the parent's
// loaded checks and callbacks only see successful initialization.
void load_c_adapter(Module &m, Libraries::Library &library) {
    auto init = reinterpret_cast<decltype(&iceblood_extension_init_v1)>(
        dlsym(library.handle, "iceblood_extension_init_v1"));
    auto with_host = reinterpret_cast<decltype(&iceblood_extension_init_host_v1)>(
        dlsym(library.handle, "iceblood_extension_init_host_v1"));
    if (!init && !with_host) throw std::runtime_error("missing Iceblood C adapter entry point");
    char error[IB_ERROR_SIZE]{};
    auto host = with_host ? ipc::query_host() : nullptr;
    const ib_extension *adapter;
    if (library.catalog_v1) {
        using Start = const ib_extension *(*)(uint64_t, const char *, char *, const ib_host *,
                                               void *, const ib_extension **);
        auto start = reinterpret_cast<Start>(dlsym(library.handle, "iceblood_duckdb_v1_catalog_init"));
        if (!start) throw std::runtime_error("C v1 adapter lacks worker catalog services");
        auto &db = *static_cast<duckdb::DatabaseInstance *>(m.db);
        DatabaseWrapper wrapper{std::make_shared<duckdb::DuckDB>(db)};
        adapter = start(IB_ABI_V1, m.path.c_str(), error, host, &wrapper, &library.adapter);
    } else if (!m.loading_dependency) {
        // A sole capi: package explicitly selects this worker's C++ ABI.
        // Ordinary C dependencies never acquire the parent database.
        using Start = const ib_extension *(*)(uint64_t, const char *, char *, const ib_host *,
                                               const ib_factory_services_v1 *, const ib_extension **);
        auto start = reinterpret_cast<Start>(dlsym(library.handle, "iceblood_duckdb_capi_init_v1"));
        if (!start) throw std::runtime_error("C v2 adapter lacks worker factory services");
        ib_factory_services_v1 services{
            &m, m.db,
            [](void *module, void (*visit)(void *, const void *), const void *data) {
                Context context(*static_cast<Module *>(module), Context::Role::bind);
                visit(context.client(), data);
            },
            [](void *module) { return has_secret_provider(*static_cast<Module *>(module)); }
        };
        adapter = start(IB_ABI_V1, m.path.c_str(), error, host, &services, &library.adapter);
    } else {
        adapter = with_host ? with_host(IB_ABI_V1, m.path.c_str(), error, host)
                            : init(IB_ABI_V1, m.path.c_str(), error);
    }
    if (!adapter) {
        error[sizeof(error) - 1] = 0;
        throw std::runtime_error(*error ? error : "C adapter initialization failed");
    }
    const auto &ext = *adapter;
    if (ext.abi != IB_ABI_V1 || (ext.size != sizeof(ib_extension) && ext.size != sizeof(ib_extension_with_types)))
        throw std::runtime_error("incompatible C dependency descriptor");
    library.adapter = adapter;
    // A package can register entirely through SQL or the worker catalog.
    // The worker still checks for published descriptors after registration.
    bool worker_only = !ext.count && !ext.functions &&
                       (host || library.catalog_v1 || (!m.loading_dependency && has_secret_provider(m)));
    if (!ext.name || ext.name != m.name ||
        (!worker_only && (!ext.count || !ext.functions || ext.count > 65535 - m.descriptors.size())))
        throw std::runtime_error("invalid C dependency descriptor");

    // C callbacks retain their own type indices. Preserve that prefix in
    // the worker registry before the C++ signatures are published.
    size_t count = 0;
    if (ext.size == sizeof(ib_extension_with_types)) {
        const auto &typed = reinterpret_cast<const ib_extension_with_types &>(ext);
        count = typed.type_count;
        if (count > 1024 || (count && !typed.types)) throw std::runtime_error("invalid C dependency types");
        for (size_t i = 0; i < count; ++i) {
            auto &type = typed.types[i];
            if (!type.fields || type.count >= 4096) throw std::runtime_error("invalid C dependency fields");
            std::vector<std::pair<std::string, uint64_t>> fields;
            for (size_t j = 0; j < type.count; ++j) {
                auto &field = type.fields[j];
                fields.emplace_back(field.name ? field.name : "", field.type);
            }
            if (m.shape(type.kind, fields) != ib_nested_type_id(i))
                throw std::runtime_error("incompatible nested type registries in C dependencies");
        }
    }
    const auto start = m.descriptors.size();
    for (size_t i = 0; i < ext.count; ++i) {
        const auto &fn = ext.functions[i];
        if (fn.kind != IB_SCALAR && fn.kind != IB_AGGREGATE && fn.kind != IB_TABLE &&
            fn.kind != IB_COPY && fn.kind != IB_REPLACEMENT && fn.kind != IB_HOOK &&
            fn.kind != IB_SETTING && fn.kind != IB_CAST && fn.kind != IB_TRY_CAST) {
            m.skip(fn.name ? fn.name : "", "unsupported C dependency callback kind");
            continue;
        }
        auto descriptor = fn;
        if (fn.kind <= IB_TABLE || fn.kind == IB_COPY || fn.kind == IB_SETTING) {
            if (!fn.name || fn.flags & IB_REGISTRATION_OWNER)
                throw std::runtime_error("invalid C dependency registration owner");
            if (m.name.size() + 1 + strnlen(fn.name, 4096) > 4095)
                throw std::runtime_error("C dependency name exceeds descriptor limit");
            auto &name = m.libraries->dependency_names.emplace_back(m.name + ":" + fn.name);
            descriptor.name = name.c_str();
            descriptor.flags |= IB_REGISTRATION_OWNER;
        }
        m.descriptors.push_back(descriptor);
        m.dependency_types.push_back(count);
    }
    if (!worker_only && start == m.descriptors.size())
        throw std::runtime_error("C dependency registered no supported functions: " + m.name);
}

// Begin/end hooks cover mapping and symbol lookup failures as well as
// exceptions from the entry point. No library is opened during preflight.
void load_entry(void *loader) {
    auto &m = connection_module(at<void *>(loader));
    auto &library = m.libraries->loaded.back();
    // Statically linked packages must keep using their own Connection methods.
    auto &file = library.adapter_path.empty() ? m.path : library.adapter_path;
    library.handle = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_DEEPBIND);
    if (!library.handle) throw std::runtime_error(runtime_error_message(m.name, dlerror()));
    if (!library.adapter_path.empty()) return load_c_adapter(m, library);
    auto symbol = m.name + "_duckdb_cpp_init";
    auto entry = reinterpret_cast<void (*)(void *)>(dlsym(library.handle, symbol.c_str()));
    if (!entry) throw std::runtime_error("missing C++ extension entry point " + symbol);
    entry(loader);
}

// Use the worker transport alone for an isolated C v1 package. The v1
// adapter checks its own ABI and owns the complete descriptor and type
// tables. No C++ catalog objects or layouts are involved.
void load_v1(Module &m, Libraries::Library &library) {
    library.handle = dlopen(library.adapter_path.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_DEEPBIND);
    if (!library.handle) throw std::runtime_error(dlerror());
    auto start = reinterpret_cast<decltype(&iceblood_extension_init_host_v1)>(
        dlsym(library.handle, "iceblood_duckdb_v1_worker_init"));
    if (!start) throw std::runtime_error("C v1 adapter lacks worker entry point");
    char error[IB_ERROR_SIZE]{};
    auto ext = start(IB_ABI_V1, m.path.c_str(), error, ipc::query_host());
    if (!ext) {
        error[sizeof(error) - 1] = 0;
        throw std::runtime_error(*error ? error : "C v1 adapter initialization failed");
    }
    if (ext->abi != IB_ABI_V1 || (ext->size != sizeof(*ext) && ext->size != sizeof(m.api)))
        throw std::runtime_error("incompatible C v1 adapter descriptor");
    library.adapter = ext;
    if (!ext->name || ext->name != m.name || !ext->count || !ext->functions || ext->count > 65535)
        throw std::runtime_error("invalid C v1 adapter descriptor");
    if (ext->size == sizeof(m.api)) m.api = *reinterpret_cast<const ib_extension_with_types *>(ext);
    else m.api.base = *ext;
}

// A package-static Connection can hold the shared graph until its library
// shuts down. Closing the parent first would then unmap the destructors of
// its catalog objects. Each worker loads one group. Register this owner
// before dlopen so its destructor runs after the packages' C++ statics.
std::unique_ptr<Module> retained;

void close_module(void *module) {
    std::unique_ptr<Module> m(static_cast<Module *>(module));
    if (m && m->catalog.use_count() > 1) retained = std::move(m);
}

const ib_extension *load(std::unique_ptr<Module> &m, const char *path) {
    // Reject incompatible or duplicate packages before running any constructor.
    auto group = packages(path);
    m->standalone_cpp = group.size() == 1 && group.front().adapter.empty();
    m->libraries = std::make_shared<Libraries>();
    auto &loaded = m->libraries->loaded;
    loaded.reserve(group.size());
    for (auto &package : group) {
        m->name = std::move(package.name);
        m->path = std::move(package.path);
        m->version = std::move(package.version);
        m->package_version = std::move(package.package_version);
        loaded.push_back({std::move(package.adapter)});
        m->loading_dependency = loaded.size() < group.size();
        if (package.c_v1 && m->name == "semantic_views") {
            // The C adapter checks the package and handshake versions before
            // dlopen. The shim checks this worker's engine version separately.
            m->version = "v2.0.1";
            loaded.back().catalog_v1 = true;
        } else if (package.c_v1) {
            load_v1(*m, loaded.back());
            m->api.base.user = m.get();
            m->api.base.close = close_module;
            return &m.release()->api.base;
        }
        load_catalog(*m, load_entry);
    }
    publish_settings(*m);
    if (m->functions.size() > 65535 - m->descriptors.size())
        throw std::runtime_error("too many extension functions");
    if (m->functions.empty() && m->descriptors.empty())
        throw std::runtime_error("C++ extension registered no supported functions");
    for (auto &fn : m->functions) m->descriptors.push_back(fn->desc);
    m->api.base = {IB_ABI_V1, m->shapes.empty() ? sizeof(ib_extension) : sizeof(ib_extension_with_types),
                   m->name.c_str(), m->version.c_str(), m->descriptors.size(), m->descriptors.data(), m.get(), close_module};
    m->api.type_count = m->shapes.size();
    m->api.types = m->shapes.data();
    return &m.release()->api.base;
}
}
}

extern "C" const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *path, char *error) {
    // The exception's what() and deleting destructor can both be in the
    // package. Keep it mapped until after the exception has been destroyed.
    std::unique_ptr<ibcpp::Module> m;
    try {
        if (abi != IB_ABI_V1 || !path || !*path) throw std::runtime_error("expected C++ extension path and ABI v1");
        m = std::make_unique<ibcpp::Module>();
        return ibcpp::load(m, path);
    } catch (const std::exception &e) {
        std::snprintf(error, IB_ERROR_SIZE, "%s", e.what());
    } catch (...) {
        std::snprintf(error, IB_ERROR_SIZE, "unknown C++ extension initialization exception");
    }
    ibcpp::close_module(m.release());
    return nullptr;
}
