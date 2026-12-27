// Standalone secret provider. Exercise the package-facing registration
// methods and the memory storage vtable without a database library.
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace duckdb {
using Text = std::string;
struct Identifier {
    Text name;
    uint64_t Hash() const;
};
struct Hash {
    size_t operator()(const Text &key) const { return Identifier{key}.Hash(); }
};
template<class T> using Map = std::unordered_map<Text, T, Hash>;
struct Type {
    void *vptr = nullptr;
    uint8_t kind = 0, id, physical, immortal = 1;
    uint32_t refs = 0;
    Text alias;
    void *extra = nullptr;
    Type(uint8_t id, uint8_t physical) : id(id), physical(physical) {}
};
Type text(25, 200), integer(13, 7);

struct Value {
    const Type *type;
    bool null;
    uint64_t value, upper;
    std::shared_ptr<void> payload;
};
struct Input {
    Text type, provider, storage, name;
    std::vector<Text> scope;
    Map<Value> options;
    uint8_t conflict, lifetime;
};
struct Object {
    std::vector<Text> scope;
    Text type, provider, name;
    bool serializable = false;
    explicit Object(const Input &input)
        : scope(input.scope), type(input.type), provider(input.provider), name(input.name) {
        if (scope.empty()) scope.push_back("demo://");
        if (scope.front() == "bad-utf8") scope.emplace_back("\xed\xa0\x80");
        if (scope.front() == "bad-field") scope.push_back("demo://b;token=forged");
        if (scope.front() == "bad-list") scope.push_back("demo://b,demo://c");
        if (scope.front() == "bad-size") scope.emplace_back((64u << 20) - 128, 'x');
    }
    virtual ~Object() = default;
    virtual int64_t score(const Text &path) const {
        if (path == "alias" && name == "deep") return 100;
        auto &prefix = scope.at(0);
        return path.compare(0, prefix.size(), prefix) ? INT64_MIN : int64_t(prefix.size());
    }
    virtual Text render(uint8_t) const { throw std::runtime_error("unexpected render"); }
    virtual void serialize(void *) const { throw std::runtime_error("unexpected write"); }
    virtual std::unique_ptr<Object> clone() const { return std::make_unique<Object>(*this); }
};
struct SecretType {
    Text name;
    void (*deserialize)();
    Text provider, extension;
};
struct CreateSecretFunction {
    Text type, provider;
    std::unique_ptr<Object> (*create)(void *, Input &);
    Map<const Type *> params;
};
struct ExtensionLoader {
    void *db;
    void RegisterSecretType(SecretType);
    void RegisterFunction(CreateSecretFunction);
};
}

namespace {
using namespace duckdb;
struct Entry {
    uint8_t lifetime;
    Text storage;
    std::unique_ptr<Object> object;
};
struct Match {
    std::unique_ptr<Entry> entry;
    int64_t score;
};
template<class T> T &field(void *p, size_t n) {
    return *reinterpret_cast<T *>(static_cast<char *>(p) + n);
}

std::unique_ptr<Object> create(void *client, Input &input) {
    if (input.lifetime != 1 || !input.storage.empty()) throw std::runtime_error("invalid persistence");
    auto &key = input.options.at("token");
    if (key.null || !key.payload || key.type->id != 25) throw std::runtime_error("missing text");
    auto value = field<Text>(key.payload.get(), 16);
    if (value != "synthetic" || input.options.at("port").value != 4111) throw std::runtime_error(value);
    if (input.name == "verify") {
        auto *db = field<void *>(client, 16);
        auto *manager = field<void *>(db, 96);
        auto *memory = field<Map<void *>>(manager, 168).at("memory");
        auto *vtable = field<void *>(memory, 0);
        auto lookup = field<Match (*)(void *, const Text &, const Text &, void *)>(vtable, 6 * sizeof(void *));
        auto result = lookup(memory, "demo://a/x", "demo", nullptr);
        if (!result.entry || result.entry->object->name != "deep" || result.entry->lifetime != 1 ||
            result.entry->storage != "memory" || result.score != 790)
            throw std::runtime_error("lookup did not reach stored provider object");
    }
    return std::make_unique<Object>(input);
}
}

extern "C" __attribute__((visibility("default"))) void cppsecrets_duckdb_cpp_init(duckdb::ExtensionLoader &loader) {
    loader.RegisterSecretType({"demo", nullptr, "fixture", "cppsecrets"});
    loader.RegisterFunction({"gcs", "fixture", create, {{"token", &text}, {"port", &integer}}});
    loader.RegisterFunction({"demo", "fixture", create, {{"token", &text}, {"port", &integer}}});
}
