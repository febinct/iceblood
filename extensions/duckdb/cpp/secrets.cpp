#include "secrets.hpp"
#include "aliases.hpp"
#include "catalog.hpp"
#include "client_services.hpp"
#include "connection.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "options.hpp"
#include <charconv>
#include <cstdlib>
#include <limits>
#include <string_view>
#include <unordered_set>

namespace duckdb {
struct CatalogTransaction {
    DatabaseInstance *db;
    ClientContext *client;
    Transaction *transaction;
    uint64_t id, bound;
    __attribute__((visibility("default"))) ClientContext &GetContext();
    __attribute__((visibility("default"))) static CatalogTransaction GetSystemCatalogTransaction(ClientContext &);
};
static_assert(sizeof(CatalogTransaction) == 40);

ClientContext &CatalogTransaction::GetContext() {
    if (!client) throw std::runtime_error("catalog transaction has no client");
    return *client;
}

CatalogTransaction CatalogTransaction::GetSystemCatalogTransaction(ClientContext &client) {
    auto &db = DatabaseInstance::GetDatabase(client);
    auto *system = ibcpp::at<AttachedDatabase *>(&db.GetDatabaseManager(), 8);
    auto &tx = Transaction::Get(client, *system);
    // The worker's immutable system catalog has one snapshot at timestamp zero.
    return {&db, &client, &tx, 0, 1};
}
}

namespace ibcpp {
namespace {
using String = std::string;
using Method = void (*)();
using Owned = std::unique_ptr<void, Destroy>;

struct Input {
    String type, provider, storage, name;
    std::vector<String> scope;
    Names<Value> options;
    uint8_t conflict, lifetime = 1;
};
static_assert(offsetof(Input, options) == 152 && offsetof(Input, conflict) == 208);
struct SecretProvider {
    String type, provider;
    Owned (*create)(void *, Input &);
    Names<LogicalType> parameters;
};
struct ProviderSet {
    String type;
    Names<SecretProvider> providers;
};
struct SecretType {
    String name;
    Method deserialize;
    String provider, extension;
};
struct SecretConfig {
    uint8_t persistence = 1; // temporary
    String path, default_path, storage = "local_file";
    bool persistent = false;
};
struct Secrets {
    std::mutex lock;
    Names<ProviderSet> functions;
    Names<SecretType> types;
    Names<Owned> stores;
    // Suppress lazy initialization of the package's on-disk catalog.
    std::atomic<bool> initialized{true};
    SecretConfig config;
    void *db;

    explicit Secrets(void *db) : db(db) {}
    [[noreturn]] static void unavailable() {
        throw std::runtime_error("persistent secrets are unavailable in Iceblood");
    }
    virtual ~Secrets() = default;
    virtual void enable(bool on) = 0;
    virtual void reset_enabled() = 0;
    virtual bool enabled() {
        std::lock_guard<std::mutex> guard(lock);
        return config.persistent;
    }
    // Choosing a default backend does not install or authorize it. In
    // particular, local_file names no built-in on-disk catalog here.
    virtual void set_storage(const String &name) {
        if (name.empty() || name.find('\0') != String::npos)
            throw std::runtime_error("invalid default secret storage");
        std::lock_guard<std::mutex> guard(lock);
        config.storage = name;
    }
    virtual void reset_storage() { set_storage("local_file"); }
    virtual String storage() {
        std::lock_guard<std::mutex> guard(lock);
        return config.storage;
    }
    virtual void set_path(const String &) { unavailable(); }
    virtual void reset_path() {}
    virtual String path() { return {}; }
};
static_assert(sizeof(SecretProvider) == 128 && sizeof(ProviderSet) == 88 && sizeof(SecretType) == 104);
static_assert(sizeof(SecretConfig) == 112 && sizeof(Secrets) == 352);
struct SessionSecrets : Secrets {
    using Secrets::Secrets;
    bool published = false;
    bool authorized = false;
    bool disabled = false;
    void enable(bool on) override {
        std::lock_guard<std::mutex> guard(lock);
        if (on && !authorized) unavailable();
        disabled = !on;
        config.persistent = on;
    }
    void reset_enabled() override {
        std::lock_guard<std::mutex> guard(lock);
        disabled = false;
        config.persistent = authorized;
    }
};

}

// These result types need external linkage or GCC makes their exported
// SecretManager and SecretStorage methods local to the worker.
namespace secret_abi {
// Owned by the provider. Use its virtual MatchScore and Clone, including
// for custom subclasses. Do not ask a provider to render key material.
struct Secret {
    void *methods;
    std::vector<String> scope;
    String type, provider, name;
    bool serializable;
    int64_t score(const String &path) const {
        return at<int64_t (*)(const Secret *, const String &)>(methods, 16)(this, path);
    }
    Owned clone() const {
        auto result = at<Owned (*)(const Secret *)>(methods, 40)(this);
        if (!result) throw std::runtime_error("failed to copy extension secret");
        return result;
    }
};
static_assert(offsetof(Secret, name) == 96 && offsetof(Secret, serializable) == 128);

struct Entry {
    uint8_t lifetime = 1;
    String storage = "memory";
    Owned secret;
    explicit Entry(const Secret &s) : secret(s.clone()) {}
};
using Result = std::unique_ptr<Entry>;
constexpr int64_t no_match = std::numeric_limits<int64_t>::min();
struct Match {
    Result entry;
    int64_t score = no_match;
};
static_assert(sizeof(Entry) == 48 && sizeof(Match) == 16);
}
using secret_abi::Entry;
using secret_abi::Match;
using secret_abi::Result;
using secret_abi::Secret;
using secret_abi::no_match;

namespace {
// SecretStorage vtable and leading fields for both Linux ABIs. There is
// one worker per session. A package's own GetSecretByName/LookupSecret
// reaches this same storage through its SecretManager, even for a client
// created after the CREATE SECRET callback finished.
struct Memory {
    String name = "memory";
    int64_t offset = 10;
    bool persistent = false;
    std::mutex lock;
    Names<Owned> entries;

    virtual ~Memory() = default;
    virtual String &storage_name() { return name; }
    virtual Result store(Owned object, uint8_t conflict, void *) {
        if (!object) throw std::runtime_error("empty extension secret");
        auto &s = at<Secret>(object.get());
        std::lock_guard<std::mutex> guard(lock);
        if (entries.count(s.name)) {
            if (conflict == 1) return {};
            if (conflict != 2) throw std::runtime_error("extension secret already exists");
        }
        auto result = std::make_unique<Entry>(s);
        entries.insert_or_assign(s.name, std::move(object));
        return result;
    }
    virtual std::vector<Entry> list(void *) {
        std::lock_guard<std::mutex> guard(lock);
        std::vector<Entry> result;
        for (auto &item : entries) result.emplace_back(at<Secret>(item.second.get()));
        return result;
    }
    virtual void drop(const String &key, uint8_t missing, void *) {
        std::lock_guard<std::mutex> guard(lock);
        if (!entries.erase(key) && !missing) throw std::runtime_error("unknown extension secret");
    }
    virtual Match lookup(const String &path, const String &type, void *) {
        std::lock_guard<std::mutex> guard(lock);
        const Secret *best = nullptr;
        int64_t score = no_match;
        for (auto &entry : entries) {
            auto &s = at<Secret>(entry.second.get());
            if (!IdentifierEqual{}(type, s.type)) continue;
            auto n = s.score(path);
            if (n == no_match) continue;
            if (n < 0 || n > INT64_MAX / 100) throw std::runtime_error("invalid secret match score");
            if (!best || n > score || (n == score && type_key(s.name) < type_key(best->name))) {
                best = &s;
                score = n;
            }
        }
        if (!best) return {};
        return {std::make_unique<Entry>(*best), score * 100 - offset};
    }
    virtual Result find(const String &key, void *) {
        std::lock_guard<std::mutex> guard(lock);
        auto it = entries.find(key);
        return it == entries.end() ? nullptr : std::make_unique<Entry>(at<Secret>(it->second.get()));
    }
    virtual bool visible() { return true; }
    virtual bool durable() const { return false; }
};

// Use the same storage objects and lookup ordering as the package's
// private manager. The backend owns the object transferred to store().
struct Backend {
    void *methods;
    String name;
    int64_t offset;
    template<class F> F method(size_t slot) { return at<F>(methods, slot * sizeof(void *)); }
    String &storage_name() { return method<String &(*)(Backend *)>(2)(this); }
    Result store(Owned object, uint8_t conflict, void *tx) {
        return method<Result (*)(Backend *, Owned, uint8_t, void *)>(3)(this, std::move(object), conflict, tx);
    }
    std::vector<Entry> list(void *tx) {
        return method<std::vector<Entry> (*)(Backend *, void *)>(4)(this, tx);
    }
    void drop(const String &key, void *tx) {
        method<void (*)(Backend *, const String &, uint8_t, void *)>(5)(this, key, 0, tx);
    }
    Match lookup(const String &path, const String &type, void *tx) {
        return method<Match (*)(Backend *, const String &, const String &, void *)>(6)(this, path, type, tx);
    }
    Result find(const String &key, void *tx) {
        return method<Result (*)(Backend *, const String &, void *)>(7)(this, key, tx);
    }
    bool visible() { return method<bool (*)(Backend *)>(8)(this); }
    bool durable() { return method<bool (*)(Backend *)>(9)(this); }
};
static_assert(offsetof(Backend, offset) == 40);

duckdb::CatalogTransaction snapshot(Context &context) {
    return duckdb::CatalogTransaction::GetSystemCatalogTransaction(at<duckdb::ClientContext>(context.client()));
}

bool permitted(const Module &m, const char *variable, const String &name) {
    auto *env = std::getenv(variable);
    if (!env) return false;
    auto expected = type_key(m.name + "." + name);
    std::string_view remaining(env);
    for (;;) {
        auto end = remaining.find(',');
        if (type_key(String(remaining.substr(0, end))) == expected) return true;
        if (end == remaining.npos) return false;
        remaining.remove_prefix(end + 1);
    }
}

[[noreturn]] void invalid() { throw std::runtime_error("invalid extension secret option"); }

// No SQL casts here. A value in a cast or an exception could reach a log.
template<class T> void number(Value &value, const String &text) {
    T parsed;
    auto end = text.data() + text.size();
    auto r = std::from_chars(text.data(), end, parsed);
    if (r.ec != std::errc() || r.ptr != end) invalid();
    std::memcpy(&value.data, &parsed, sizeof(parsed));
}

Value convert(const LogicalType &type, String text) {
    Value value{type, false};
    switch (type.id()) {
    case 10:
        text = type_key(text);
        if (text == "true" || text == "1" || text == "yes" || text == "t") value.data.lo = 1;
        else if (text != "false" && text != "0" && text != "no" && text != "f") invalid();
        break;
    case 11: number<int8_t>(value, text); break;
    case 12: number<int16_t>(value, text); break;
    case 13: number<int32_t>(value, text); break;
    case 14: number<int64_t>(value, text); break;
    case 22: number<float>(value, text); break;
    case 23: number<double>(value, text); break;
    case 25: case 26: value.set_bytes(std::move(text)); break;
    case 28: number<uint8_t>(value, text); break;
    case 29: number<uint16_t>(value, text); break;
    case 30: number<uint32_t>(value, text); break;
    case 31: number<uint64_t>(value, text); break;
    default: invalid();
    }
    return value;
}

bool discovers_credentials(const SecretProvider &fn) {
    auto provider = type_key(fn.provider);
    return provider == "credential_chain" || (type_key(fn.type) == "azure" && provider == "managed_identity");
}

// The parent package names the whole worker, including its dependencies.
// Resolve the same qualifier for lookup and creation, but pass only the
// registered name to the provider and its SecretManager.
const SecretProvider *resolve(const Module &m, const Secrets &manager, const String &type, String provider) {
    auto it = manager.functions.find(type);
    if (it == manager.functions.end()) return nullptr;
    auto dot = provider.find('.');
    if (dot != String::npos) {
        if (!IdentifierEqual{}(m.name, provider.substr(0, dot))) return nullptr;
        provider.erase(0, dot + 1);
        if (provider.empty()) return nullptr;
    } else if (provider.empty()) {
        auto kind = manager.types.find(type);
        if (kind == manager.types.end()) return nullptr;
        provider = kind->second.provider;
    }
    const auto &all = it->second.providers;
    auto entry = all.find(provider);
    if (entry == all.end() || !entry->second.create) return nullptr;
    return &entry->second;
}

// NUL-separated fields, all explicitly terminated. The host rejects NUL
// in individual fields. Newlines, punctuation and UTF-8 pass unchanged.
String take(std::string_view &source) {
    auto end = source.find('\0');
    if (end == source.npos) invalid();
    String field(source.substr(0, end));
    source.remove_prefix(end + 1);
    return field;
}

// A collection starts with an empty key and a list/map tag followed
// by its decimal element count. Scalar fields keep their original framing.
size_t collection_size(const String &header, bool map, std::string_view fields) {
    if (header.front() != (map ? 'm' : 'l')) invalid();
    size_t count;
    auto end = header.data() + header.size();
    auto n = std::from_chars(header.data() + 1, end, count);
    if (n.ec != std::errc() || n.ptr != end || count > 65535 || count > fields.size()) invalid();
    return count;
}

Value option_value(const LogicalType &type, const String &header, std::string_view &fields) {
    if (header.empty()) return convert(type, take(fields));
    if (!supported_option(type, true) || (type.id() != 101 && type.id() != 102)) invalid();
    bool map = type.id() == 102;
    auto count = collection_size(header, map, fields);
    auto child = type.child();
    std::unordered_set<String> keys;
    std::vector<Value> items;
    items.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (!map) items.push_back(convert(child, take(fields)));
        else {
            auto key = take(fields);
            if (!keys.emplace(key).second) invalid();
            Value entry{child};
            entry.set_children({convert(child.child(0), std::move(key)), convert(child.child(1), take(fields))});
            items.push_back(std::move(entry));
        }
    }
    Value value{type};
    value.set_children(std::move(items));
    return value;
}

// The provider can synthesize scopes. Validate its bytes before storing
// the object, including separators in the catalog's semicolon-delimited
// fields and comma-delimited scope list.
void check_metadata(std::string_view text, bool scope = false) {
    for (size_t i = 0; i < text.size();) {
        unsigned char c = text[i++];
        if (c < 32 || c == 127 || c == ';' || (scope ? c == ',' : c == '=')) invalid();
        if (c < 128) continue;
        size_t remaining = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (c < 0xc2 || c > 0xf4 || remaining > text.size() - i) invalid();
        unsigned char next = text[i];
        if ((c == 0xe0 && next < 0xa0) || (c == 0xed && next >= 0xa0) ||
            (c == 0xf0 && next < 0x90) || (c == 0xf4 && next >= 0x90)) invalid();
        while (remaining--)
            if ((text[i++] & 0xc0) != 0x80) invalid();
    }
}

String metadata(const Secret &s) {
    // extension.scalar charges the call frame, vector and validity bytes
    // against the same 64 MiB as the string. Leave 4 KiB for these and
    // charge the host's three-word string descriptor per split scope.
    constexpr size_t limit = (64u << 20) - 4096;
    String reply = s.serializable ? "true" : "false";
    size_t left = limit - reply.size();
    for (auto &scope : s.scope) {
        if (left < 25 || scope.size() > left - 25) invalid();
        left -= 25 + scope.size();
        check_metadata(scope, true);
        reply += '\0';
        reply += scope;
    }
    return reply;
}

Backend &backend(Secrets &manager, const String &storage) {
    return at<Backend>(manager.stores.at(storage).get());
}

// Only structural metadata crosses the worker boundary. In particular,
// never ask the storage's objects for a textual representation. Newline
// delimits rows and NUL delimits columns, both rejected by check_metadata.
String inventory(Module &m, Backend &store) {
    Context context(m, Context::Role::bind);
    auto tx = snapshot(context);
    String reply;
    const uint8_t lifetime = store.durable() ? 2 : 1;
    size_t left = (64u << 20) - 4096;
    for (auto &entry : store.list(&tx)) {
        if (!entry.secret || entry.lifetime != lifetime || !IdentifierEqual{}(entry.storage, store.storage_name()))
            invalid();
        const auto &s = at<Secret>(entry.secret.get());
        // Bound the split fields as well as their bytes, including the
        // three-word string descriptors for a row and its variable scopes.
        if (left < 160 || s.scope.size() > (left - 160) / 24) invalid();
        left -= 160 + s.scope.size() * 24;
        if (!reply.empty()) reply += '\n';
        reply += lifetime == 2 ? "persistent" : "temporary";
        for (auto field : {&s.name, &s.type, &s.provider}) {
            if (field->empty() || field->size() > left) invalid();
            check_metadata(*field);
            left -= field->size();
            reply += '\0';
            reply += *field;
        }
        auto detail = metadata(s);
        if (detail.size() > left) invalid();
        left -= detail.size();
        reply += '\0';
        reply += detail;
    }
    return reply;
}

String create(Module &m, Secrets &manager, const String &name, std::string_view fields, bool custom) {
    Input input;
    input.type = take(fields);
    input.provider = take(fields);
    input.name = name;
    input.conflict = take(fields) == "replace" ? 2 : 0;
    auto fn = resolve(m, manager, input.type, input.provider);
    if (!fn || name.empty()) invalid();
    if ((custom || discovers_credentials(*fn)) && input.provider.find('.') == String::npos) invalid();
    if (custom) {
        input.storage = take(fields);
        auto lifetime = take(fields);
        if (input.storage.empty() || type_key(input.storage) == "memory") invalid();
        if (lifetime == "persistent") input.lifetime = 2;
        else if (lifetime != "temporary") invalid();
    }
    auto &target = backend(manager, custom ? input.storage : "memory");
    if (target.durable() != (input.lifetime == 2)) invalid();
    if (input.lifetime == 2 && !manager.enabled()) Secrets::unavailable();
    input.provider = fn->provider;
    check_metadata(name);
    check_metadata(input.type);
    check_metadata(input.provider);
    while (!fields.empty()) {
        auto key = take(fields);
        String header;
        if (key.empty()) {
            header = take(fields);
            key = take(fields);
            if (key.empty() || header.empty()) invalid();
        }
        check_metadata(key);
        if (key == "scope") {
            size_t count = header.empty() ? 1 : collection_size(header, false, fields);
            for (size_t i = 0; i < count; ++i) input.scope.push_back(take(fields));
            continue;
        }
        auto param = fn->parameters.find(key);
        if (param == fn->parameters.end()) throw std::runtime_error("unknown extension secret option");
        if (!input.options.emplace(key, option_value(param->second, header, fields)).second)
            throw std::runtime_error("duplicate extension secret option");
    }
    Context context(m, Context::Role::bind);
    const auto conflict = input.conflict;
    auto result = fn->create(context.client(), input);
    if (!result) throw std::runtime_error("extension secret provider returned no object");
    const auto &s = at<Secret>(result.get());
    if (!IdentifierEqual{}(s.name, name) || !IdentifierEqual{}(s.type, fn->type) ||
        !IdentifierEqual{}(s.provider, fn->provider)) invalid();
    auto reply = metadata(s);
    auto tx = snapshot(context);
    if (!target.store(std::move(result), conflict, &tx)) invalid();
    return reply;
}
}

void make_secrets(Module &m) {
    auto manager = std::make_shared<SessionSecrets>(m.db);
    manager->stores.emplace("memory", Owned(new Memory));
    at<void *>(m.db, 96) = manager.get();
    m.secret_state = std::move(manager);
}

bool has_secret_provider(const Module &m) {
    return m.secret_state && !std::static_pointer_cast<SessionSecrets>(m.secret_state)->functions.empty();
}

void publish_secrets(Module &m) {
    auto manager = std::static_pointer_cast<SessionSecrets>(m.secret_state);
    manager->published = true;
    // A private SecretManager enumerates these maps as well. Exclude
    // unapproved backends even from its implicit path lookups.
    for (auto it = manager->stores.begin(); it != manager->stores.end();) {
        auto &name = it->first;
        if (type_key(name) == "memory") { ++it; continue; }
        if (!it->second || name.empty() || type_key(name) == "transaction") {
            m.skip(m.name, "invalid extension secret storage");
        } else if (!permitted(m, "ICEBLOOD_EXTENSION_SECRET_STORES", name)) {
            std::fprintf(stderr, "DuckDB disabled: %.200s: custom secret storage %.200s requires host permission\n",
                         m.name.c_str(), name.c_str());
        } else {
            if (at<Backend>(it->second.get()).durable()) manager->authorized = true;
            ++it;
            continue;
        }
        it = manager->stores.erase(it);
    }
    manager->config.persistent = manager->authorized && !manager->disabled;
    bool active = manager->stores.size() > 1;
    for (auto &type : manager->functions) {
        auto &providers = type.second.providers;
        for (auto it = providers.begin(); it != providers.end();) {
            auto &fn = it->second;
            if (!fn.create) m.skip(type.first, "missing secret provider callback");
            for (auto &param : fn.parameters) {
                if (supported_option(param.second, true)) continue;
                m.skip(type.first, "unsupported secret option type for " + param.first);
            }
            if (discovers_credentials(fn) && !permitted(m, "ICEBLOOD_EXTENSION_CREDENTIAL_PROVIDERS", fn.provider)) {
                std::fprintf(stderr, "DuckDB disabled: %.200s: %.200s secret provider %.200s requires host permission\n",
                             m.name.c_str(), type.first.c_str(), fn.provider.c_str());
                it = providers.erase(it);
                continue;
            }
            if (fn.create) active = true;
            ++it;
        }
    }
    for (auto &type : manager->types)
        if (!manager->functions.count(type.first)) m.skip(type.first, "no secret provider registered");
    if (!active) return;
    add_hook(m, "secret", [manager, &m](const String &action, const String &key, const String &payload)
        -> std::optional<String> {
        auto &memory = at<Memory>(manager->stores.at("memory").get());
        if (action == "provider") {
            auto fn = resolve(m, *manager, key, payload);
            if (!fn) return {};
            return payload.find('.') == String::npos ? fn->provider : m.name + "." + fn->provider;
        }
        try {
            if (action == "inventory") {
                if (type_key(key) == "memory" || !manager->stores.count(key)) return {};
                return inventory(m, backend(*manager, key));
            }
            if (action == "create" || action == "create_in")
                return create(m, *manager, key, payload, action == "create_in");
            if (action == "drop_from") {
                Context context(m, Context::Role::bind);
                auto tx = snapshot(context);
                backend(*manager, payload).drop(key, &tx);
                return "ok";
            }
            if (action == "match_in") {
                std::string_view fields(payload);
                auto &target = backend(*manager, key);
                auto type = take(fields);
                if (!target.visible()) return {};
                Context context(m, Context::Role::bind);
                auto tx = snapshot(context);
                auto result = target.lookup(String(fields), type, &tx);
                if (!result.entry || !result.entry->secret || result.score == no_match) return {};
                auto &s = at<Secret>(result.entry->secret.get());
                if (!IdentifierEqual{}(s.type, type)) invalid();
                check_metadata(s.name);
                return std::to_string(result.score) + '\0' + s.name;
            }
            if (action == "drop") {
                memory.drop(key, 0, nullptr);
                return "ok";
            }
            if (action == "score") {
                auto result = memory.find(key, nullptr);
                if (result) {
                    auto n = at<Secret>(result->secret.get()).score(payload);
                    if (n >= 0) return std::to_string(n);
                    if (n != no_match) invalid();
                }
                return {};
            }
        } catch (...) {
            // A provider's diagnostic may include an entire connection string.
            throw std::runtime_error("extension secret operation failed");
        }
        return {};
    });
}
}

// Imported registration entry points use the same maps as packages
// containing their own copies of the loader methods.
namespace duckdb {
#define EXPORT __attribute__((visibility("default")))
struct SecretEntry;
struct BaseSecret;
struct SecretMatch {
    EXPORT const BaseSecret &GetSecret() const;
};
struct SecretStorage {
    virtual ~SecretStorage() = default;
    EXPORT static ibcpp::Match SelectBestMatch(SecretEntry &, const std::string &, int64_t, SecretMatch &);
};
template<class T, class D = std::default_delete<T>, bool = true> struct unique_ptr { std::unique_ptr<T, D> value; };

struct SecretManager {
    EXPORT static SecretManager &Get(DatabaseInstance &);
    EXPORT static SecretManager &Get(ClientContext &);
    EXPORT void LoadSecretStorage(unique_ptr<SecretStorage>);
    EXPORT void SetEnablePersistentSecrets(bool);
    EXPORT void ResetEnablePersistentSecrets();
    EXPORT bool PersistentSecretsEnabled();
    EXPORT void SetDefaultStorage(const std::string &);
    EXPORT void ResetDefaultStorage();
    EXPORT std::string DefaultStorage();
    EXPORT void SetPersistentSecretPath(const std::string &);
    EXPORT void ResetPersistentSecretPath();
    EXPORT std::string PersistentSecretPath();
    EXPORT ibcpp::Result GetSecretByName(CatalogTransaction, const std::string &, const std::string &);
    EXPORT ibcpp::Match LookupSecret(CatalogTransaction, const std::string &, const std::string &);
    EXPORT std::vector<ibcpp::Entry> AllSecrets(CatalogTransaction);
    ibcpp::SessionSecrets &state() { return ibcpp::at<ibcpp::SessionSecrets>(this); }
};
#undef EXPORT

const BaseSecret &SecretMatch::GetSecret() const {
    auto &match = ibcpp::at<ibcpp::Match>(this);
    if (!match.entry || !match.entry->secret) throw std::runtime_error("no matching extension secret");
    return ibcpp::at<BaseSecret>(match.entry->secret.get());
}

ibcpp::Match SecretStorage::SelectBestMatch(SecretEntry &entry, const std::string &path, int64_t offset,
                                            SecretMatch &current) {
    auto &candidate = ibcpp::at<ibcpp::Entry>(&entry);
    if (!candidate.secret) ibcpp::invalid();
    auto &secret = ibcpp::at<ibcpp::Secret>(candidate.secret.get());
    auto score = secret.score(path);
    auto &prior = ibcpp::at<ibcpp::Match>(&current);
    const auto *winner = prior.entry.get();
    auto best = prior.score;
    if (score != ibcpp::no_match) {
        if (score < 0 || __builtin_mul_overflow(score, int64_t{100}, &score) ||
            __builtin_sub_overflow(score, offset, &score) || score == ibcpp::no_match)
            throw std::runtime_error("invalid extension secret match score");
        if (!winner || score > best ||
            (score == best && secret.name < ibcpp::at<ibcpp::Secret>(winner->secret.get()).name)) {
            winner = &candidate;
            best = score;
        }
    }
    if (!winner) return {};
    // The callback can dispose of both candidates immediately after the call.
    auto copy = std::make_unique<ibcpp::Entry>(ibcpp::at<ibcpp::Secret>(winner->secret.get()));
    copy->lifetime = winner->lifetime;
    copy->storage = winner->storage;
    return {std::move(copy), best};
}

SecretManager &SecretManager::Get(DatabaseInstance &db) { return *ibcpp::at<SecretManager *>(&db, 96); }
SecretManager &SecretManager::Get(ClientContext &client) { return Get(DatabaseInstance::GetDatabase(client)); }

void SecretManager::SetEnablePersistentSecrets(bool on) { state().enable(on); }
void SecretManager::ResetEnablePersistentSecrets() { state().reset_enabled(); }
bool SecretManager::PersistentSecretsEnabled() { return state().enabled(); }
void SecretManager::SetDefaultStorage(const std::string &name) { state().set_storage(name); }
void SecretManager::ResetDefaultStorage() { state().reset_storage(); }
std::string SecretManager::DefaultStorage() { return state().storage(); }
void SecretManager::SetPersistentSecretPath(const std::string &path) { state().set_path(path); }
void SecretManager::ResetPersistentSecretPath() { state().reset_path(); }
std::string SecretManager::PersistentSecretPath() { return state().path(); }

void SecretManager::LoadSecretStorage(unique_ptr<SecretStorage> storage) {
    ibcpp::Owned owned(storage.value.release());
    if (!owned) throw std::runtime_error("empty extension secret storage");
    auto &target = ibcpp::at<ibcpp::Backend>(owned.get());
    auto name = target.storage_name();
    ibcpp::check_metadata(name);
    auto &manager = state();
    std::lock_guard<std::mutex> guard(manager.lock);
    if (manager.published || name.empty() || ibcpp::type_key(name) == "transaction" || manager.stores.count(name))
        throw std::runtime_error("invalid extension secret storage registration");
    for (auto &item : manager.stores)
        if (ibcpp::at<ibcpp::Backend>(item.second.get()).offset == target.offset)
            throw std::runtime_error("duplicate extension secret storage tie-break offset");
    manager.stores.emplace(std::move(name), std::move(owned));
}

ibcpp::Result SecretManager::GetSecretByName(CatalogTransaction tx, const std::string &name, const std::string &storage) {
    if (!storage.empty()) return ibcpp::backend(state(), storage).find(name, &tx);
    ibcpp::Result result;
    for (auto &item : state().stores) {
        auto found = ibcpp::at<ibcpp::Backend>(item.second.get()).find(name, &tx);
        if (!found) continue;
        if (result) throw std::runtime_error("ambiguous extension secret name");
        result = std::move(found);
    }
    return result;
}

ibcpp::Match SecretManager::LookupSecret(CatalogTransaction tx, const std::string &path, const std::string &type) {
    ibcpp::Match best;
    for (auto &item : state().stores) {
        auto &store = ibcpp::at<ibcpp::Backend>(item.second.get());
        if (!store.visible()) continue;
        auto match = store.lookup(path, ibcpp::type_key(type), &tx);
        if (match.entry && match.score > best.score) best = std::move(match);
    }
    return best;
}

std::vector<ibcpp::Entry> SecretManager::AllSecrets(CatalogTransaction tx) {
    std::vector<ibcpp::Entry> result;
    for (auto &item : state().stores)
        for (auto &entry : ibcpp::at<ibcpp::Backend>(item.second.get()).list(&tx))
            result.push_back(std::move(entry));
    return result;
}

struct SecretType : ibcpp::SecretType {};
struct CreateSecretFunction : ibcpp::SecretProvider {};

void ExtensionLoader::RegisterSecretType(SecretType type) {
    auto &manager = *ibcpp::at<ibcpp::Secrets *>(db, 96);
    std::lock_guard<std::mutex> guard(manager.lock);
    if (type.name.empty() || !manager.types.emplace(type.name, std::move(type)).second)
        throw std::runtime_error("invalid or duplicate extension secret type");
}

void ExtensionLoader::RegisterFunction(CreateSecretFunction fn) {
    auto &manager = *ibcpp::at<ibcpp::Secrets *>(db, 96);
    std::lock_guard<std::mutex> guard(manager.lock);
    if (fn.type.empty() || fn.provider.empty() || !fn.create)
        throw std::runtime_error("invalid extension secret provider");
    auto &set = manager.functions[fn.type];
    set.type = fn.type;
    if (!set.providers.emplace(fn.provider, std::move(fn)).second)
        throw std::runtime_error("duplicate extension secret provider");
}
}
