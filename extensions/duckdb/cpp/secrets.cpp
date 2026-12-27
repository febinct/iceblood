#include "secrets.hpp"
#include "aliases.hpp"
#include "catalog.hpp"
#include "connection.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "options.hpp"
#include <charconv>
#include <limits>
#include <string_view>
#include <unordered_set>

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
    String path, default_path, storage;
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
    virtual void enable(bool on) { if (on) unavailable(); }
    virtual void reset_enabled() {}
    virtual bool enabled() { return false; }
    virtual void set_storage(const String &) { unavailable(); }
    virtual void reset_storage() {}
    virtual String storage() { return {}; }
    virtual void set_path(const String &) { unavailable(); }
    virtual void reset_path() {}
    virtual String path() { return {}; }
};
static_assert(sizeof(SecretProvider) == 128 && sizeof(ProviderSet) == 88 && sizeof(SecretType) == 104);
static_assert(sizeof(SecretConfig) == 112 && sizeof(Secrets) == 352);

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

String create(Module &m, Secrets &manager, Memory &memory, const String &name, std::string_view fields) {
    Input input;
    input.type = take(fields);
    input.provider = take(fields);
    input.name = name;
    input.conflict = take(fields) == "replace" ? 2 : 0;
    auto fn = resolve(m, manager, input.type, input.provider);
    if (!fn || name.empty() || discovers_credentials(*fn)) invalid();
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
    auto result = fn->create(context.client(), input);
    if (!result) throw std::runtime_error("extension secret provider returned no object");
    const auto &s = at<Secret>(result.get());
    if (!IdentifierEqual{}(s.name, name) || !IdentifierEqual{}(s.type, fn->type) ||
        !IdentifierEqual{}(s.provider, fn->provider)) invalid();
    auto reply = metadata(s);
    memory.store(std::move(result), input.conflict, nullptr);
    return reply;
}
}

void make_secrets(Module &m) {
    auto manager = std::make_shared<Secrets>(m.db);
    manager->stores.emplace("memory", Owned(new Memory));
    at<void *>(m.db, 96) = manager.get();
    m.secret_state = std::move(manager);
}

void publish_secrets(Module &m) {
    auto manager = std::static_pointer_cast<Secrets>(m.secret_state);
    if (manager->stores.size() > 1) m.skip(m.name, "custom secret storage is unavailable");
    bool active = false;
    for (auto &type : manager->functions) {
        for (auto &item : type.second.providers) {
            auto &fn = item.second;
            if (!fn.create) m.skip(type.first, "missing secret provider callback");
            else if (discovers_credentials(fn))
                m.skip(type.first, "credential discovery by secret provider " + fn.provider + " is unavailable");
            else {
                active = true;
                for (auto &param : fn.parameters) {
                    if (supported_option(param.second, true)) continue;
                    m.skip(type.first, "unsupported secret option type for " + param.first);
                }
            }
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
            if (action == "create") return create(m, *manager, memory, key, payload);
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
