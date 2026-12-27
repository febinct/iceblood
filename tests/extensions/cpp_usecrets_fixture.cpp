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
        if (path == "custom-match" && provider == "stored") return 30;
        if (path == "existing://tie" && (name == "seed" || name == "old")) return 15;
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

struct SecretEntry {
    uint8_t lifetime;
    Text storage;
    std::unique_ptr<Object> object;
};
struct SecretMatch {
    std::unique_ptr<SecretEntry> entry;
    int64_t score;
    const Object &GetSecret() const;
};
template<class T> T &field(void *p, size_t n) {
    return *reinterpret_cast<T *>(static_cast<char *>(p) + n);
}

struct ClientContext;
struct AttachedDatabase;
struct DatabaseManager;
struct DatabaseInstance {
    static DatabaseInstance &GetDatabase(ClientContext &);
    DatabaseManager &GetDatabaseManager();
};
struct Transaction {
    static Transaction &Get(ClientContext &, AttachedDatabase &);
};
struct CatalogTransaction {
    DatabaseInstance *db;
    ClientContext *client;
    Transaction *transaction;
    uint64_t id, bound;
    ClientContext &GetContext();
    static CatalogTransaction GetSystemCatalogTransaction(ClientContext &);
};
template<class T, class D = std::default_delete<T>, bool = true> struct unique_ptr { std::unique_ptr<T, D> value; };

struct SecretManager {
    virtual ~SecretManager() = default;
    virtual void SetEnablePersistentSecrets(bool) = 0;
    virtual void ResetEnablePersistentSecrets() = 0;
    virtual bool PersistentSecretsEnabled() = 0;
    virtual void SetDefaultStorage(const Text &) = 0;
    virtual void ResetDefaultStorage() = 0;
    virtual Text DefaultStorage() = 0;
    virtual void SetPersistentSecretPath(const Text &) = 0;
    virtual void ResetPersistentSecretPath() = 0;
    virtual Text PersistentSecretPath() = 0;
    static SecretManager &Get(DatabaseInstance &);
    static SecretManager &Get(ClientContext &);
    void LoadSecretStorage(unique_ptr<struct SecretStorage>);
    std::unique_ptr<SecretEntry> GetSecretByName(CatalogTransaction, const Text &, const Text &);
    SecretMatch LookupSecret(CatalogTransaction, const Text &, const Text &);
    std::vector<SecretEntry> AllSecrets(CatalogTransaction);
};

// Keep all test objects in this worker, even when testing the persistence
// flag. Calling any of these methods without explicit opt-in is an error.
struct SecretStorage {
    Text name;
    int64_t offset;
    bool persistent;
    Map<std::unique_ptr<Object>> objects;
    unsigned lookups = 0;

    SecretStorage(Text name, int64_t offset, bool persistent)
        : name(std::move(name)), offset(offset), persistent(persistent) {}
    void seed(const Text &key, const Text &scope) {
        Input input{"demo", "stored", name, key, {scope}, {}, 0, 2};
        objects.insert_or_assign(key, std::make_unique<Object>(input));
    }
    virtual ~SecretStorage() = default;
    virtual Text &get_name() { return name; }
    static SecretMatch SelectBestMatch(SecretEntry &, const Text &, int64_t, SecretMatch &);
    static void check(CatalogTransaction *tx) {
        if (!tx || !tx->db || !tx->client || !tx->transaction || tx->id || tx->bound != 1)
            throw std::runtime_error("missing callback snapshot");
        auto &client = tx->GetContext();
        auto &db = DatabaseInstance::GetDatabase(client);
        auto *system = field<AttachedDatabase *>(&db.GetDatabaseManager(), 8);
        if (&db != tx->db || &Transaction::Get(client, *system) != tx->transaction)
            throw std::runtime_error("wrong system transaction");
    }
    SecretEntry copy(const Object &obj) {
        return SecretEntry{uint8_t(persistent ? 2 : 1), name, obj.clone()};
    }
    virtual std::unique_ptr<SecretEntry> store(std::unique_ptr<Object> obj, uint8_t conflict, CatalogTransaction *tx) {
        check(tx);
        if ((objects.count(obj->name) ? 2 : 0) != conflict) throw std::runtime_error("bad conflict mode");
        if (obj->name == "reject") throw std::runtime_error("storage-sensitive-sentinel");
        auto result = std::make_unique<SecretEntry>(copy(*obj));
        objects.insert_or_assign(obj->name, std::move(obj));
        return result;
    }
    virtual std::vector<SecretEntry> list(CatalogTransaction *tx) {
        check(tx);
        std::vector<SecretEntry> result;
        for (auto &item : objects) result.push_back(copy(*item.second));
        return result;
    }
    virtual void drop(const Identifier &key, uint8_t missing, CatalogTransaction *tx) {
        check(tx);
        if (missing || !objects.erase(key.name)) throw std::runtime_error("bad drop");
        // Model a backend rotating a second entry outside SQL.
        if (name == "archive" && key.name == "seed") {
            objects.erase("old");
            seed("rotated", "rotated://");
        }
    }
    virtual SecretMatch lookup(const Text &path, const Text &type, CatalogTransaction *tx) {
        check(tx);
        if (path == "existing://once" && ++lookups != 1) throw std::runtime_error("duplicate storage lookup");
        SecretMatch best{nullptr, INT64_MIN};
        for (auto &item : objects) {
            auto &obj = *item.second;
            if (obj.type != type) continue;
            auto candidate = copy(obj);
            best = SelectBestMatch(candidate, path, offset, best);
        }
        return best;
    }
    virtual std::unique_ptr<SecretEntry> find(const Text &key, CatalogTransaction *tx) {
        check(tx);
        return objects.count(key) ? std::make_unique<SecretEntry>(copy(*objects.at(key))) : nullptr;
    }
    virtual bool visible() { return name != "hidden"; }
    virtual bool durable() const { return persistent; }
};
}

namespace {
using namespace duckdb;
std::unique_ptr<Object> discover(void *, Input &input) {
    // Synthetic provider only. It must not consult any external service,
    // configuration file or environment for credentials.
    if (input.provider == "credential_chain") {
        auto &v = input.options.at("chain");
        if (field<Text>(v.payload.get(), 16) != "synthetic") throw std::runtime_error("chain-sensitive-sentinel");
    } else if (input.provider != "managed_identity" || !input.options.empty()) {
        throw std::runtime_error("unexpected discovery parameters");
    }
    input.scope = {"synthetic://"};
    return std::make_unique<Object>(input);
}

std::unique_ptr<Object> stored(void *client, Input &input) {
    auto &settings = SecretManager::Get(*static_cast<ClientContext *>(client));
    if (settings.DefaultStorage() != "durable" || !settings.PersistentSecretPath().empty())
        throw std::runtime_error("unexpected secret storage settings");
    if (input.lifetime == 2 && !settings.PersistentSecretsEnabled())
        throw std::runtime_error("approved durable store was disabled");
    if (input.name == "inspect") {
        auto &manager = SecretManager::Get(*static_cast<ClientContext *>(client));
        auto tx = CatalogTransaction::GetSystemCatalogTransaction(*static_cast<ClientContext *>(client));
        SecretStorage::check(&tx);
        auto found = manager.GetSecretByName(tx, "custom", "vault");
        auto match = manager.LookupSecret(tx, "demo://a/x", "DEMO");
        if (!found || found->object->name != "custom" || !match.entry || match.entry->storage != "vault" ||
            match.score != 795 || match.GetSecret().name != "custom" || manager.AllSecrets(tx).size() != 2)
            throw std::runtime_error("custom manager lookup failed");
    } else if (input.storage.empty() || input.lifetime != (input.storage == "durable" || input.storage == "archive" ? 2 : 1)) {
        throw std::runtime_error("wrong storage or lifetime");
    }
    return std::make_unique<Object>(input);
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
        auto lookup = field<SecretMatch (*)(void *, const Text &, const Text &, void *)>(vtable, 6 * sizeof(void *));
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
    loader.RegisterFunction({"azure", "managed_identity", discover, {{"client_id", &text}}});
    loader.RegisterFunction({"gcs", "credential_chain", discover, {{"chain", &text}}});
    loader.RegisterFunction({"demo", "stored", stored, {}});
    auto &manager = SecretManager::Get(*static_cast<DatabaseInstance *>(loader.db));
    // A package can select its backend during registration without
    // granting itself permission to persist secrets or select a directory.
    manager.SetDefaultStorage("durable");
    if (manager.DefaultStorage() != "durable" || manager.PersistentSecretsEnabled())
        throw std::runtime_error("registration enabled persistence");
    bool denied = false;
    try { manager.SetEnablePersistentSecrets(true); } catch (...) { denied = true; }
    if (!denied) throw std::runtime_error("unexpected persistence grant");
    denied = false;
    try { manager.SetPersistentSecretPath("fixture-only"); } catch (...) { denied = true; }
    if (!denied) throw std::runtime_error("unexpected directory grant");
    manager.ResetEnablePersistentSecrets();
    manager.ResetDefaultStorage();
    if (manager.DefaultStorage() != "local_file" || manager.PersistentSecretsEnabled())
        throw std::runtime_error("reset enabled persistence");
    manager.SetDefaultStorage("durable");
    manager.LoadSecretStorage({std::make_unique<SecretStorage>("vault", 5, false)});
    manager.LoadSecretStorage({std::make_unique<SecretStorage>("hidden", 15, false)});
    manager.LoadSecretStorage({std::make_unique<SecretStorage>("durable", 20, true)});
    auto archive = std::make_unique<SecretStorage>("archive", 25, true);
    archive->seed("seed", "existing://");
    archive->seed("old", "old://");
    manager.LoadSecretStorage({std::move(archive)});
    loader.RegisterSecretType({"demo", nullptr, "fixture", "cppsecrets"});
    loader.RegisterFunction({"gcs", "fixture", create, {{"token", &text}, {"port", &integer}}});
    loader.RegisterFunction({"demo", "fixture", create, {{"token", &text}, {"port", &integer}}});
    loader.RegisterFunction({"demo", "collections", collections,
                             {{"passwords", &strings}, {"metadata_parameters", &mapping}}});
}
