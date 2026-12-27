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
struct Pair : Type {
    std::vector<std::pair<Text, const Type *>> fields{{"key", &text}, {"value", &text}};
    Pair() : Type(100, 24) { kind = 5; }
} pair_type;
struct Collection : Type {
    const Type *child;
    Collection(uint8_t id, const Type *element) : Type(id, 23), child(element) { kind = 4; }
} strings(101, &text), mapping(102, &pair_type);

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

std::unique_ptr<Object> explicit_auth(void *, Input &input) {
    if (input.provider != "config" && input.provider != "service_principal" && input.provider != "access_token")
        throw std::runtime_error("unexpected provider");
    for (const auto &item : input.options) {
        const auto &v = item.second;
        if (v.null || !v.payload || v.type->id != 25 || field<Text>(v.payload.get(), 16) != "synthetic")
            throw std::runtime_error("invalid literal");
    }
    return std::make_unique<Object>(input);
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

std::unique_ptr<Object> collections(void *, Input &input) {
    auto children = [](const Value &v, const Type *type) -> const std::vector<Value> & {
        if (v.null || v.type != type || !v.payload || field<uint8_t>(v.payload.get(), 8) != 2)
            throw std::runtime_error("bad collection");
        return field<std::vector<Value>>(v.payload.get(), 16);
    };
    auto string = [](const Value &v) {
        if (v.null || v.type != &text || !v.payload || field<uint8_t>(v.payload.get(), 8) != 1)
            throw std::runtime_error("bad text");
        return field<Text>(v.payload.get(), 16);
    };
    auto &passwords = children(input.options.at("passwords"), &strings);
    auto &pairs = children(input.options.at("metadata_parameters"), &mapping);
    // Duplicate map keys must be rejected before reaching the provider.
    if (input.name == "duplicate_options") return std::make_unique<Object>(input);
    if (input.name == "empty_options") {
        if (!passwords.empty() || !pairs.empty()) throw std::runtime_error("expected empty collections");
    } else {
        if (passwords.size() != 3 || string(passwords.at(0)) != "it's,synthetic" ||
            string(passwords.at(1)) != "NULL" || !string(passwords.at(2)).empty() || pairs.size() != 2 ||
            input.scope != std::vector<Text>{"demo://a", "demo://b"})
            throw std::runtime_error("changed option or scope");
        auto &first = children(pairs.at(0), &pair_type), &second = children(pairs.at(1), &pair_type);
        if (string(first.at(0)) != "K" || string(first.at(1)) != "x=y" ||
            string(second.at(0)) != "k" || string(second.at(1)) != "café")
            throw std::runtime_error("changed map");
    }
    return std::make_unique<Object>(input);
}
}

// A worker that only registers a provider sharing a built-in name.
extern "C" __attribute__((visibility("default"))) void cppconfig_duckdb_cpp_init(duckdb::ExtensionLoader &loader) {
    loader.RegisterFunction({"gcs", "config", explicit_auth, {{"key_id", &text}, {"secret", &text}}});
}

extern "C" __attribute__((visibility("default"))) void cppsecrets_duckdb_cpp_init(duckdb::ExtensionLoader &loader) {
    cppconfig_duckdb_cpp_init(loader);
    for (auto kind : {"s3", "r2", "aws"})
        loader.RegisterFunction({kind, "config", explicit_auth, {{"key_id", &text}, {"secret", &text}}});
    loader.RegisterFunction({"iceberg", "config", explicit_auth, {{"token", &text}}});
    loader.RegisterFunction({"azure", "config", explicit_auth, {{"connection_string", &text}}});
    loader.RegisterFunction({"azure", "access_token", explicit_auth, {{"access_token", &text}}});
    loader.RegisterFunction({"azure", "service_principal", explicit_auth,
                             {{"tenant_id", &text}, {"client_id", &text}, {"client_secret", &text}}});
    loader.RegisterFunction({"azure", "managed_identity", explicit_auth, {{"client_id", &text}}});
    loader.RegisterFunction({"gcs", "credential_chain", explicit_auth, {{"chain", &text}}});
    loader.RegisterSecretType({"demo", nullptr, "fixture", "cppsecrets"});
    loader.RegisterFunction({"gcs", "fixture", create, {{"token", &text}, {"port", &integer}}});
    loader.RegisterFunction({"demo", "fixture", create, {{"token", &text}, {"port", &integer}}});
    loader.RegisterFunction({"demo", "collections", collections,
                             {{"passwords", &strings}, {"metadata_parameters", &mapping}}});
}
