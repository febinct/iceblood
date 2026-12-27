#include "aliases.hpp"
#include "registration.hpp"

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
    if (type.id() == enum_id || type.id() == variant_id || type.id() == array_id ||
        type.id() == sqlnull_id || type.id() == tuple_id || type.id() == union_id) return true;
    if (type.physical() == 23) return has_alias(type.child());
    for (size_t i = 0; i < type.child_count(); ++i)
        if (has_alias(type.child(i))) return true;
    return false;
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
