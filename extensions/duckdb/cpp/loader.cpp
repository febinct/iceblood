#include "abi.hpp"
#include <array>
#include <dlfcn.h>
#include <fstream>
#include <string_view>

#if !defined(__linux__) || !defined(__aarch64__) || !defined(__GLIBCXX__) || !_GLIBCXX_USE_CXX11_ABI
#error "The C++ extension adapter requires Linux ARM64 and the libstdc++ C++11 ABI"
#endif

namespace ibcpp {
namespace {
void metadata(Module &m, const std::string &path) {
    constexpr std::string_view suffix = ".duckdb_extension";
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos || path.size() <= slash + 1 + suffix.size() ||
        path.compare(path.size() - suffix.size(), suffix.size(), suffix))
        throw std::runtime_error("expected an explicit path to a .duckdb_extension");
    m.name = path.substr(slash + 1, path.size() - slash - 1 - suffix.size());
    if (m.name.size() > 255 || m.name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
        throw std::runtime_error("invalid C++ extension filename");

    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open C++ extension");
    std::array<char, 256> footer{};
    input.seekg(-512, std::ios::end);
    if (!input.read(footer.data(), footer.size())) throw std::runtime_error("invalid DuckDB extension metadata");
    auto field = [&](size_t i) {
        std::string value(footer.data() + 32 * i, 32);
        while (!value.empty() && !value.back()) value.pop_back();
        return value;
    };
    if (field(7) != "4" || (!field(3).empty() && field(3) != "CPP"))
        throw std::runtime_error("not a DuckDB C++ extension");
    if (field(6) != "linux_arm64") throw std::runtime_error("unsupported DuckDB C++ platform");
    m.path = path;
    m.package_version = field(4);
    m.version = field(5);
    if (m.version != "v2.0.1" && m.version != "v2.0.0")
        throw std::runtime_error("unsupported DuckDB C++ version");
}

void close_module(void *module) { delete static_cast<Module *>(module); }

const ib_extension *load(std::unique_ptr<Module> &m, const char *path) {
    metadata(*m, path);
    // Statically linked packages must keep using their own Connection methods.
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_DEEPBIND);
    if (!library) throw std::runtime_error(dlerror());
    m->library.reset(library, [](void *lib) { dlclose(lib); });
    auto symbol = m->name + "_duckdb_cpp_init";
    auto entry = reinterpret_cast<void (*)(void *)>(dlsym(library, symbol.c_str()));
    if (!entry) throw std::runtime_error("missing C++ extension entry point " + symbol);
    load_catalog(*m, entry);
    if (m->functions.empty()) throw std::runtime_error("C++ extension registered no supported functions");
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
    return nullptr;
}
