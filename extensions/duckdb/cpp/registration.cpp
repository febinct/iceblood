#include "abi.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "scalar.hpp"
#include "settings.hpp"
#include "tables.hpp"
#include "vectors.hpp"
#include "types.hpp"
#include <algorithm>
#include <map>
#include <unordered_set>

namespace ibcpp {
LogicalType argument_type(const Module &m, const Function &fn, size_t i, const ib_call &call) {
    const auto expected = fn.args.at(i);
    if (call.args) {
        if (i >= call.argc) throw std::runtime_error("missing C++ argument");
        const auto runtime = call.args[i].type;
        if (!runtime || ib_any_parameter(runtime) || (!ib_any_parameter(expected) && runtime != expected))
            throw std::runtime_error("C++ argument type mismatch");
        if (ib_any_parameter(expected)) {
            auto concrete = [&](const Module &owner) {
                auto type = make_type(owner, runtime);
                if (fn.declared.empty()) return type;
                if (i < fn.names.size() && fn.names[i] && !std::strcmp(fn.names[i], "**kwargs")) {
                    if (fn.keyword_type) {
                        // The host casts each field to its storage tag before
                        // packing. Restore aliases and specialized logical types
                        // on this newly constructed, private STRUCT.
                        auto target = parameter_target(copy_type(fn.declared.at(i)));
                        auto storage = make_type(owner, fn.keyword_type);
                        const auto &fields = keyword_fields(type);
                        for (const auto &field : fields)
                            if (!(field.second == storage)) throw std::runtime_error("C++ keyword argument type mismatch");
                        for (auto &field : at<std::vector<std::pair<std::string, LogicalType>>>(type.info, 56))
                            field.second = target;
                    }
                    return type;
                }
                auto declared = copy_type(fn.declared.at(i));
                return specialize_parameter(owner, declared, call, i);
            };
            if (runtime < IB_NESTED(0) + m.shapes.size()) return concrete(m);
            // The worker validates the combined shape graph. Only the
            // copied LogicalType outlives the callback, including for an
            // aggregate whose bind data survives until finalization.
            const auto &extra = reinterpret_cast<const ib_call_with_types &>(call);
            if (!extra.types || extra.type_count > 1024 - m.shapes.size())
                throw std::runtime_error("invalid C++ argument shape table");
            Module view;
            view.shapes = m.shapes;
            view.shapes.insert(view.shapes.end(), extra.types, extra.types + extra.type_count);
            return concrete(view);
        }
    }
    if (fn.declared.empty()) return make_type(m, expected);
    auto declared = copy_type(fn.declared.at(i));
    return call.args ? specialize_parameter(m, declared, call, i) : parameter_target(declared);
}

LogicalType result_type(const Module &m, const Function &fn) {
    if (!fn.definition) return make_type(m, fn.desc.result);
    return copy_type(&at<const void *>(fn.definition.get(), layout::signature + layout::result));
}

namespace {
using Definition = std::shared_ptr<const void>;
static_assert(sizeof(std::string) == 32 && sizeof(Definition) == 16 && sizeof(void *) == 8);

// Read the libstdc++ vector header without instantiating a vector of a foreign type.
struct Array {
    uintptr_t begin, end, capacity;

    size_t count(size_t stride) const {
        if (end < begin || capacity < end || (!begin && capacity) || (end - begin) % stride)
            throw std::runtime_error("invalid registration array");
        return (end - begin) / stride;
    }
    const void *element(size_t i, size_t stride) const {
        return reinterpret_cast<const void *>(begin + i * stride);
    }
};

Array array(const void *base, size_t offset) {
    Array result;
    std::memcpy(&result, static_cast<const char *>(base) + offset, sizeof result);
    return result;
}

bool identifier(const std::string &name) {
    if (name.empty() || name.size() > 4095 || (name[0] >= '0' && name[0] <= '9')) return false;
    // SQL accepts non-ASCII bytes in identifiers. The host validates
    // the complete descriptor as UTF-8 before adding it to the catalog.
    for (unsigned char c : name)
        if (!(c >= 128 || c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
            return false;
    return true;
}

bool function_name(const std::string &name, bool scalar) {
    if (name.empty() || name.size() > 4095) return false;
    auto valid = [scalar](const std::string &part) {
        return identifier(part) || (scalar && part == "!__postfix") || (scalar && !part.empty() &&
            part.find_first_not_of("+-*/<>=~!@#%^&|?") == std::string::npos &&
            part.find("--") == std::string::npos && part.find("/*") == std::string::npos &&
            part.find("*/") == std::string::npos);
    };
    auto dot = name.find('.');
    if (dot == std::string::npos) return valid(name);
    if (!identifier(name.substr(0, dot)) || !valid(name.substr(dot + 1))) return false;
    auto schema = type_key(name.substr(0, dot));
    return schema != "main" && schema != "pg_catalog" && schema != "memory" && schema != "system" &&
           schema != "temp" && schema != "information_schema";
}

const char *parameter_name(const void *param) {
    const auto &name = at<std::string>(param);
    if (name.empty() || name.size() > 4095 || name.find('\0') != std::string::npos)
        throw std::runtime_error("invalid parameter name");
    return name.c_str();
}

uint64_t parameter(Module &m, Function &fn, const void *logical) {
    auto declared = copy_type(logical);
    const bool table = fn.desc.kind == IB_TABLE && declared.id() == 103;
    const bool lambda = fn.desc.kind == IB_SCALAR && is_lambda(declared);
    uint64_t type = table ? IB_VARCHAR : lambda ? IB_LAMBDA : parameter_type(m, declared, fn.desc.kind == IB_TABLE);
    fn.args.push_back(type);
    fn.declared.push_back(logical);
    return type;
}

// A trailing **kwargs receives only supplied options. Canonical options
// precede aliases, which share the original logical type declaration.
void options(Module &m, Function &fn, const void *raw, const void *kwargs) {
    const auto *schema = at<const void *>(raw, layout::signature + layout::typed_kwargs);
    const auto first = fn.args.size();
    auto add_slot = [&](const char *name) {
        fn.parameter_flags(fn.names.size(), true, true);
        fn.names.push_back(name);
        fn.defaults.push_back(nullptr);
    };
    if (!schema) {
        if (first == IB_MAX_WIDE_ARGS) return m.skip(fn.name, "too many parameters for **kwargs");
        const auto *type = &at<const void *>(kwargs, layout::parameter_type);
        auto declared = parameter_target(copy_type(type));
        if (!is_any(declared)) {
            fn.keyword_type = parameter_type(m, declared, fn.desc.kind == IB_TABLE);
            if (ib_any_parameter(fn.keyword_type)) throw std::runtime_error("unsupported polymorphic **kwargs type");
        }
        fn.desc.flags |= IB_WIDE_ARGS;
        fn.args.push_back(IB_ANY);
        fn.declared.push_back(type);
        add_slot("**kwargs");
        return;
    }
    auto entries = array(schema, 0);
    size_t count = entries.count(layout::option_size);
    for (size_t i = 0; i < count; ++i) {
        const auto *entry = entries.element(i, layout::option_size);
        const char *name = parameter_name(entry);
        if (!std::strcmp(name, "**kwargs")) throw std::runtime_error("reserved **kwargs option name");
        size_t shapes = m.shapes.size(), fields = m.fields.size();
        try {
            if (fn.args.size() == IB_MAX_WIDE_ARGS)
                throw std::runtime_error("too many parameters");
            parameter(m, fn, &at<const void *>(entry, layout::option_type));
        } catch (const std::runtime_error &err) {
            m.shapes.resize(shapes);
            m.fields.resize(fields);
            m.skip(fn.name, std::string("unsupported option ") + name + ": " + err.what());
            continue;
        }
        add_slot(name);
    }

    const auto end = fn.args.size();
    for (size_t i = first; i < end; ++i) {
        auto *entry = static_cast<const char *>(fn.declared[i]) - layout::option_type;
        auto aliases = array(entry, layout::option_aliases);
        auto n = aliases.count(sizeof(std::string));
        for (size_t j = 0; j < n; ++j) {
            if (fn.args.size() == IB_MAX_WIDE_ARGS)
                return m.skip(fn.name, "too many parameters for keyword aliases");
            auto *name = parameter_name(aliases.element(j, sizeof(std::string)));
            if (!std::strcmp(name, "**kwargs")) throw std::runtime_error("reserved **kwargs alias");
            // Reuse the declaration so binding can recover the canonical
            // option even for ANY and nested types.
            fn.args.push_back(fn.args[i]);
            fn.declared.push_back(fn.declared[i]);
            add_slot(name);
        }
    }
}

void parameters(Module &m, Function &fn, const void *raw) {
    auto params = array(raw, layout::signature);
    size_t count = params.count(layout::parameter_size);
    if (count > IB_MAX_WIDE_ARGS + 1) throw std::runtime_error("too many parameters");
    for (size_t i = 0; i < count; ++i) {
        const void *param = params.element(i, layout::parameter_size);
        auto kind = at<uint8_t>(param, layout::parameter_kind);
        if (kind == layout::kwargs && i + 1 == count) {
            options(m, fn, raw, param);
            break;
        }
        if (kind > layout::keyword || i >= IB_MAX_WIDE_ARGS)
            throw std::runtime_error("invalid C++ function signature");
        const void *value = at<const void *>(param, layout::default_value);
        if (kind != layout::keyword) {
            if (fn.table.base.positional != i || (fn.desc.flags & IB_VARIADIC))
                throw std::runtime_error("positional parameter after keyword or varargs");
            ++fn.table.base.positional;
            if (kind == layout::varargs) {
                if (value) throw std::runtime_error("variadic parameter with default");
                fn.desc.flags |= IB_VARIADIC;
            }
        }
        auto type = parameter(m, fn, &at<const void *>(param, layout::parameter_type));
        if (value) {
            if (ib_any_parameter(type) && at<Value>(value).is_null && has_any(copy_type(value))) {
                // ANY is a type pattern, never a vector lane. An omitted
                // untyped NULL stays SQLNULL throughout bind and execution.
                static const Value null{sqlnull_type()};
                value = &null;
            } else if (ib_any_parameter(type)) {
                Module schema;
                read_type(schema, value);
                bind_any(copy_type(fn.declared.back()), copy_type(value));
            } else if (!at<uint8_t>(value, 8)) {
                auto target = parameter_target(copy_type(fn.declared.back()));
                if (!(copy_type(value) == target)) value = cast_default(fn, at<Value>(value), target);
            }
        }
        fn.parameter_flags(i, value != nullptr, false);
        fn.defaults.push_back(value);
        fn.names.push_back(kind == layout::standard || kind == layout::keyword ? parameter_name(param) : nullptr);
    }
    std::unordered_set<std::string> names;
    for (auto name : fn.names)
        if (name && !names.emplace(type_key(name)).second)
            throw std::runtime_error(std::string("duplicate parameter ") + name);
    fn.table.base.names = fn.names.data();
    if (fn.args.size() > 64 || fn.keyword_type || (fn.desc.flags & IB_VARIADIC)) fn.desc.flags |= IB_WIDE_ARGS;
    if (fn.desc.kind != IB_TABLE && (!names.empty() || fn.has_optional() || (fn.desc.flags & IB_WIDE_ARGS)))
        fn.desc.flags |= IB_PARAMETERS;
}

void describe(Module &m, Function &fn) {
    const void *raw = fn.definition.get();
    if (!raw) throw std::runtime_error("missing function definition");
    parameters(m, fn, raw);
    if (fn.desc.flags & IB_WINDOW) return register_window(m, fn, raw);
    if (fn.desc.kind == IB_TABLE) {
        register_table(m, fn, raw);
        return;
    }
    auto handling = at<uint8_t>(raw, layout::properties + layout::null_handling);
    if (handling > 1) throw std::runtime_error("unknown null handling");
    if (handling) fn.desc.flags |= IB_CALLED_ON_NULL;
    auto stability = at<uint8_t>(raw, layout::properties);
    if (stability > 2) throw std::runtime_error("unknown C++ function stability");
    if (stability == 1) fn.desc.flags |= IB_VOLATILE;
    if (stability == 2) fn.desc.flags |= IB_STATEMENT_STABLE;
    auto properties = static_cast<const uint8_t *>(raw) + layout::properties;
    if (properties[4]) fn.desc.flags |= IB_CAPTURE_ALIASES;
    if (properties[4] || properties[5]) fn.desc.flags |= IB_EXPRESSION_NAMES;
    if (properties[6]) fn.desc.flags |= IB_ORDERED;
    if (fn.desc.kind == IB_SCALAR) {
        register_scalar(m, fn, raw);
    } else {
        register_aggregate(m, fn, raw);
    }
}

// Some nested and specialized types lack a distinct host signature.
// Prefer plain storage only when the binder cannot tell them apart.
using Key = std::vector<std::pair<std::string, uint64_t>>;
struct Candidate {
    std::unique_ptr<Function> fn;
    bool alias, ambiguous = false;
};

std::string folded(std::string name) {
    for (auto &c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return name;
}

// The module interns exact names for output. In an input signature the
// binder folds STRUCT fields at every depth, but a CRS is case-sensitive.
struct InputTypes {
    std::map<uint64_t, uint64_t> normalized;
    std::map<std::pair<uint64_t, Key>, uint64_t> shapes;

    uint64_t key(const Module &m, uint64_t tag) {
        if (tag < IB_NESTED(0)) return tag;
        auto known = normalized.find(tag);
        if (known != normalized.end()) return known->second;
        const auto &shape = m.shapes.at(tag - IB_NESTED(0));
        Key fields;
        for (size_t i = 0; i < shape.count; ++i) {
            const auto &field = shape.fields[i];
            std::string name = field.name ? field.name : "";
            if (shape.kind == IB_STRUCT || shape.kind == IB_UNION) name = folded(std::move(name));
            fields.emplace_back(std::move(name), key(m, field.type));
        }
        auto id = shapes.emplace(std::make_pair(shape.kind, std::move(fields)),
                                 ib_nested_type_id(shapes.size())).first->second;
        normalized.emplace(tag, id);
        return id;
    }
};

Key signature(const Function &fn, InputTypes &types) {
    size_t positional = fn.table.base.positional;
    Key key;
    for (size_t i = 0; i < fn.args.size(); ++i) {
        auto tag = logical_id(fn.declared[i]) == 103 ? UINT64_C(0xffff) : types.key(*fn.module, fn.args[i]);
        if (i + 1 == positional && (fn.desc.flags & IB_VARIADIC)) tag |= UINT64_C(1) << 63;
        auto name = i < positional ? std::string{} : folded(fn.names[i]);
        name += '\0'; // Parameter names cannot contain NUL.
        name += type_key(sql_alias(copy_type(fn.declared[i])));
        key.emplace_back(std::move(name), tag);
    }
    std::sort(key.begin() + positional, key.end());
    return key;
}
}

void publish(Module &m, uint8_t catalog_type, const std::string &name, const std::vector<Definition> &overloads,
             const DefinitionOwners &owners) {
    uint64_t kind;
    switch (catalog_type) {
    case layout::window:
    case layout::scalar: kind = IB_SCALAR; break;
    case layout::aggregate: kind = IB_AGGREGATE; break;
    case layout::table: kind = IB_TABLE; break;
    default: return m.skip(name, "unsupported catalog entry");
    }
    if (!function_name(name, kind == IB_SCALAR)) return m.skip(name, "unsupported function name");
    if (overloads.empty()) return m.skip(name, "empty function set");
    InputTypes types;
    std::map<Key, Candidate> candidates;
    bool alias_warning = false;
    auto consider = [&](std::unique_ptr<Function> fn) {
        bool alias = std::any_of(fn->declared.begin(), fn->declared.end(),
                                 [](const void *type) { return has_alias(copy_type(type)); });
        auto key = signature(*fn, types);
        auto [it, added] = candidates.try_emplace(std::move(key));
        auto &choice = it->second;
        if (!added) {
            if (fn->desc.kind == IB_TABLE && plan_only(*fn) != plan_only(*choice.fn)) {
                if (!plan_only(*fn)) choice = {std::move(fn), alias};
                return;
            }
            if (choice.alias == alias) {
                choice.ambiguous = true;
                return;
            }
            if (!alias_warning) m.skip(name, "alias overload conflicts with its storage type");
            alias_warning = true;
            if (alias) return;
        }
        choice = {std::move(fn), alias};
    };
    // Some packages append an existing definition to their own overload
    // set. Only pointer identity proves the callbacks and defaults coincide.
    std::unordered_set<const void *> seen;
    for (const auto &definition : overloads) {
        if (!seen.emplace(definition.get()).second) continue;
        auto fn = std::make_unique<Function>();
        fn->module = &m;
        fn->name = name;
        fn->desc.kind = kind;
        if (catalog_type == layout::window) fn->desc.flags |= IB_WINDOW;
        fn->definition = definition;
        RegistrationOwner registration(m, m.owner(owners, definition));
        size_t shapes = m.shapes.size(), fields = m.fields.size();
        try {
            describe(m, *fn);
            describe_aliases(*fn);
        } catch (const std::runtime_error &err) {
            m.shapes.resize(shapes);
            m.fields.resize(fields);
            m.skip(name, err.what());
            continue;
        }
        consider(std::move(fn));
    }
    for (auto &entry : candidates) {
        auto &choice = entry.second;
        RegistrationOwner registration(m, m.owner(owners, choice.fn->definition));
        if (choice.ambiguous) m.skip(name, "indistinguishable C++ overloads");
        else {
            // The host resolves names against the actual binder and other
            // packages. The worker dispatches by index and keeps the original.
            choice.fn->desc.flags |= IB_QUALIFY_ON_CONFLICT;
            m.add(std::move(choice.fn));
        }
    }
}
}

namespace ibcpp {
Function expand_variadic(const Function &fn, size_t argc) {
    auto n = fn.args.size();
    const auto positional = fn.table.base.positional;
    if (!positional || positional > n || argc > IB_MAX_WIDE_ARGS || argc + 1 < n)
        throw std::runtime_error("invalid C++ variadic argument count");
    const size_t slot = positional - 1;
    const size_t repeats = argc + 1 - n;
    Function expanded = fn;
    expanded.args.clear();
    expanded.declared.clear();
    expanded.names.clear();
    expanded.defaults.clear();
    expanded.table.base.optional = expanded.table.options = 0;
    expanded.tail.clear();
    expanded.table.base.positional = slot + repeats;
    for (size_t i = 0; i < argc; ++i) {
        size_t from = i < slot ? i : i < slot + repeats ? slot : i + 1 - repeats;
        expanded.args.push_back(fn.args[from]);
        expanded.declared.push_back(fn.declared.at(from));
        expanded.names.push_back(fn.names.at(from));
        expanded.defaults.push_back(fn.defaults.at(from));
        expanded.parameter_flags(i, fn.optional(from), fn.option(from));
    }
    expanded.table.base.names = expanded.names.data();
    return expanded;
}

const std::vector<std::pair<std::string, LogicalType>> &keyword_fields(const LogicalType &type) {
    if (type.id() != 100 || !type.child_count()) throw std::runtime_error("expected a STRUCT for **kwargs");
    return at<std::vector<std::pair<std::string, LogicalType>>>(type.info, 56);
}

namespace {
std::string resolved_name(const Function &fn, size_t i) {
    if (fn.option(i)) {
        // Every alias shares the canonical declaration.
        if (!std::strcmp(fn.names[i], "**kwargs")) return "**kwargs";
        return at<std::string>(static_cast<const char *>(fn.declared[i]) - layout::option_type);
    }
    auto *param = static_cast<const char *>(fn.declared[i]) - layout::parameter_type;
    return at<uint8_t>(param, layout::parameter_kind) == layout::varargs ? "" : at<std::string>(param);
}
}

Arguments::Arguments(Function &source, const ib_call &call) {
    if (call.argc > ((source.desc.flags & IB_WIDE_ARGS) ? IB_MAX_WIDE_ARGS : IB_MAX_ARGS) || (call.argc && !call.args))
        throw std::runtime_error("invalid C++ argument count");
    if (call.other) constants = at<uint64_t>(call.other);
    if (call.argc < 64 && (constants >> call.argc))
        throw std::runtime_error("invalid C++ literal mask");
    if (!(source.desc.flags & IB_PARAMETERS)) {
        if (source.desc.kind == IB_SCALAR && call.argc != source.args.size())
            throw std::runtime_error("wrong C++ scalar argument count");
        for (size_t i = 0; i < source.declared.size(); ++i) {
            names.push_back(resolved_name(source, i));
            if (ib_any_parameter(source.args.at(i))) {
                auto pattern = copy_type(source.declared[i]);
                if (has_template(pattern))
                    bind_templates(templates, pattern, argument_type(*source.module, source, i, call));
            }
        }
        return;
    }
    present = reinterpret_cast<const ib_call_with_types &>(call).present;
    mapped = std::make_unique<Function>((source.desc.flags & IB_VARIADIC)
                                       ? expand_variadic(source, call.argc) : source);
    auto &fn = *mapped;
    if (call.argc != fn.args.size() || (call.argc < 64 && (present >> call.argc)))
        throw std::runtime_error("invalid C++ argument presence mask");
    const auto mask = constants;
    constants = 0;
    std::unordered_set<std::string> seen;
    std::vector<bool> literal_slots;
    auto add = [&](std::string name, LogicalType type, const Value *value) {
        if (names.size() == IB_MAX_WIDE_ARGS) throw std::runtime_error("too many C++ arguments");
        if (names.size() >= fn.table.base.positional && !seen.emplace(type_key(name)).second)
            throw std::runtime_error("duplicate C++ argument " + name);
        names.push_back(std::move(name));
        types.push_back(std::move(type));
        literals.push_back(value ? *value : Value{});
        literal_slots.push_back(value != nullptr);
        if (value) literals.back().type = types.back();
    };
    for (size_t i = 0; i < call.argc; ++i) {
        const bool supplied = ibcpp::supplied(call, present, i);
        if (i >= 64) present_tail.push_back(supplied);
        const bool option = fn.option(i);
        if (!supplied && option) continue;
        if (!supplied && !fn.defaults.at(i)) throw std::runtime_error("missing required C++ argument");
        auto name = resolved_name(fn, i);
        auto &input = call.args[i];
        auto type = supplied ? argument_type(*fn.module, fn, i, call)
                             : ib_any_parameter(fn.args[i]) ? copy_type(fn.defaults[i])
                             : parameter_target(copy_type(fn.declared[i]));
        auto literal = supplied ? nullptr : static_cast<const Value *>(fn.defaults[i]);
        Value value;
        const bool constant = supplied && call.other &&
            (i < 64 ? (mask >> i) & 1 : argument_flags(call, i) & IB_LITERAL);
        if (vectors.size() >= 64) extra.push_back(constant ? IB_LITERAL : 0);
        if (constant) {
            if (!call.count) throw std::runtime_error("missing C++ literal value");
            value = make_value(type, input);
            literal = &value;
            if (vectors.size() < 64) constants |= UINT64_C(1) << vectors.size();
        }
        if (option && name == "**kwargs") {
            packed = true;
            const auto &fields = keyword_fields(type);
            for (size_t j = 0; j < fields.size(); ++j) {
                add(fields[j].first, fields[j].second, literal ? &literal->children().at(j) : nullptr);
            }
        } else {
            auto declaration = copy_type(fn.declared[i]);
            if (ib_any_parameter(fn.args[i])) bind_templates(templates, declaration, type);
            if (declaration.id() == any_id && at<uint8_t>(declaration.info, 8))
                constraints.emplace_back(names.size(), declaration);
            add(std::move(name), type, literal);
        }
        vectors.push_back(input);
        input_types.push_back(type);
        defaults.push_back(supplied ? nullptr : literal);
    }
    // Only the resolved argument list reaches bind callbacks. Pointers in
    // this private signature are owned here, never by the host call frame.
    fn.args.assign(types.size(), IB_ANY);
    fn.declared.resize(types.size());
    fn.defaults.resize(types.size());
    fn.names.resize(types.size());
    for (size_t i = 0; i < types.size(); ++i) {
        fn.declared[i] = &types[i];
        fn.names[i] = names[i].c_str();
        fn.defaults[i] = literal_slots[i] ? &literals[i] : nullptr;
        if (i < defaults.size() && defaults[i]) defaults[i] = &literals[i];
    }
    fn.table.base.names = fn.names.data();
}

bool Arguments::valid(const ib_call &call, uint64_t row) const {
    if (!mapped) {
        for (size_t i = 0; i < call.argc; ++i)
            if (!call.args[i].valid[row]) return false;
        return true;
    }
    for (size_t i = 0; i < vectors.size(); ++i) {
        if (defaults[i]) {
            if (defaults[i]->is_null) return false;
        } else if (!vectors[i].valid[row]) return false;
    }
    if (packed) {
        auto value = make_value(input_types.back(), vectors.back(), row);
        for (auto &child : value.children()) if (child.is_null) return false;
    }
    return true;
}

std::unique_ptr<Chunk> Arguments::chunk(Module &m, const ib_call &call, const std::vector<LogicalType> &logical,
                                       uint64_t count, uint64_t offset) const {
    if (!mapped) return std::make_unique<Chunk>(m, call.args, call.argc, count, offset, constants, &logical);
    auto result = std::make_unique<Chunk>(m, vectors.data(), vectors.size(), count, offset,
                                          constants, &input_types, &defaults, &extra);
    if (packed) result->expand_last_struct();
    return result;
}
}
