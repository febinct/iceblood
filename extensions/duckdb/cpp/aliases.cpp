#include "aliases.hpp"
#include "registration.hpp"
#include "context.hpp"

namespace ibcpp {
uint64_t alias_type(Module &, const LogicalType &type, uint64_t storage) {
    if (type.has_extension()) throw std::runtime_error("unsupported C++ extension type metadata");
    const auto &name = type.alias();
    if (name.size() > 4095 || name.find('\0') != std::string::npos)
        throw std::runtime_error("invalid C++ type alias");
    if (name == "JSON") {
        if (storage != IB_VARCHAR) throw std::runtime_error("C++ JSON alias requires VARCHAR");
        return IB_JSON;
    }
    // In particular, geography 0.1.2 stores a tagged S2 object in a BLOB.
    // Only the package's s2_aswkb/s2_geogfromwkb can translate its bytes.
    return storage;
}

bool has_alias(const LogicalType &type) {
    if (!type.alias().empty()) return type.alias() != "JSON";
    // A storage overload must also win over a type that requires conversion.
    if (type.id() == enum_id || type.id() == variant_id || type.id() == array_id || type.id() == type_id ||
        type.id() == sqlnull_id || type.id() == tuple_id) return true;
    if (type.physical() == 23) return type.child_count() && has_alias(type.child());
    for (size_t i = 0; i < type.child_count(); ++i)
        if (has_alias(type.child(i))) return true;
    return false;
}

// A named list and a list of named elements can have identical storage.
// Preserve the nearest alias, including its depth for unnamed outer lists.
std::string sql_alias(const LogicalType &type) {
    if (type.id() == 51) return "POINTER";
    auto current = type;
    std::string suffix;
    while (current.id() == 101 && current.child_count() && current.alias().empty()) {
        if (suffix.size() >= 64) throw std::runtime_error("C++ type nesting exceeds 32 levels");
        suffix += "[]";
        current = current.child();
    }
    const auto &name = current.alias();
    if (name.empty() || name == "JSON") return {};
    if (name.size() >= 2 && name.compare(name.size() - 2, 2, "[]") == 0)
        throw std::runtime_error("ambiguous C++ list alias");
    return name + suffix;
}

std::string encoded_alias(const LogicalType &type) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (unsigned char c : sql_alias(type)) {
        result += digits[c >> 4];
        result += digits[c & 15];
    }
    return result;
}

void describe_aliases(Function &fn) {
    std::string suffix = ":";
    if (fn.desc.kind != IB_TABLE && !(fn.desc.flags & IB_RESOLVE_SCALAR))
        suffix += encoded_alias(result_type(*fn.module, fn));
    for (auto type : fn.declared) suffix += ":" + encoded_alias(copy_type(type));
    if (suffix.size() == 1 + fn.args.size()) return;
    if (fn.name.size() + suffix.size() > 4095)
        throw std::runtime_error("C++ aliases exceed descriptor limit");
    fn.descriptor_name = fn.name + suffix;
    fn.desc.flags |= IB_TYPE_ALIASES;
}

ib_field aliased_field(std::string &name, uint64_t tag, const LogicalType &type) {
    auto alias = encoded_alias(type);
    if (!alias.empty()) {
        if (alias.size() + 1 + name.size() > 4095)
            throw std::runtime_error("C++ alias exceeds field descriptor limit");
        name = alias + ":" + name;
        tag |= IB_ALIASED_FIELD;
    }
    return {name.c_str(), tag};
}

std::string type_key(std::string name) {
    for (char &c : name)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return name;
}

namespace {
// TypeConstructor is a SimpleFunction with a bind pointer. A type registered
// without explicit constructors accepts no modifiers and returns its base.
struct Modifier {
    std::string name;
    LogicalType type;
    std::shared_ptr<void> default_value;
    uint8_t kind, named;
};
static_assert(sizeof(Modifier) == layout::parameter_size && offsetof(Modifier, kind) == layout::parameter_kind);

struct Constructor {
    virtual ~Constructor() = default;
    std::string name, extra;
    std::vector<std::string> path;
    std::string empty;
    std::vector<Modifier> parameters;
    std::shared_ptr<void> kwargs;
    LogicalType result = type_type();
    LogicalType (*bind)(const void *) = [](const void *input) {
        return copy_type(at<const void *>(input, 8));
    };

    explicit Constructor(const std::string &name) : name(name), path{"system", "main", name} {}

    // Supplied overloads can be shared with a previous catalog entry. Copy
    // their signatures and callbacks, qualifying only the new definitions.
    Constructor(const std::string &name, const void *source) : Constructor(name) {
        if (!source) throw std::runtime_error("missing C++ type constructor");
        extra = at<std::string>(source, 40);
        parameters = at<decltype(parameters)>(source, layout::signature);
        kwargs = at<decltype(kwargs)>(source, layout::signature + layout::typed_kwargs);
        result = copy_type(static_cast<const char *>(source) + layout::signature + layout::result);
        bind = at<decltype(bind)>(source, 176);
        if (!bind) throw std::runtime_error("missing C++ type constructor callback");
    }
};
static_assert(sizeof(Constructor) == 184);
}

TypeConstructors type_constructors(const std::string &name, const void *info) {
    auto set = at<TypeConstructors>(info, 336);
    set.name = name;
    for (auto &definition : set.definitions)
        definition = std::make_shared<Constructor>(name, definition.get());
    if (set.definitions.empty()) set.definitions.push_back(std::make_shared<Constructor>(name));
    return set;
}
}
