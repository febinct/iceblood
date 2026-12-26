#include "abi.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "registration.hpp"
#include "types.hpp"
#include <algorithm>
#include <map>
#include <unordered_set>

namespace ibcpp {
LogicalType argument_type(const Module &m, const Function &fn, size_t i, const ib_call &call) {
    const auto expected = fn.args.at(i);
    if (fn.desc.kind == IB_SCALAR && i >= call.argc && i < fn.defaults.size() && fn.defaults[i])
        return copy_type(expected == IB_ANY ? fn.defaults[i] : fn.declared.at(i));
    if (call.args) {
        if (i >= call.argc) throw std::runtime_error("missing C++ argument");
        const auto runtime = call.args[i].type;
        if (!runtime || runtime == IB_ANY || (expected != IB_ANY && runtime != expected))
            throw std::runtime_error("C++ argument type mismatch");
        if (expected == IB_ANY) {
            // LIST(ANY) is polymorphic in its element type only. A
            // primitive or a struct must never enter the package as a list.
            auto concrete = [&](const Module &owner) {
                auto type = make_type(owner, runtime);
                if (!fn.declared.empty() && logical_id(fn.declared.at(i)) == 101 && type.id() != 101)
                    throw std::runtime_error("expected a LIST argument for " + fn.name);
                return type;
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
    return fn.declared.empty() ? make_type(m, expected) : copy_type(fn.declared.at(i));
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
    for (char c : name)
        if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')))
            return false;
    return true;
}

bool builtin(std::string name) {
    static const std::string names =
#include "builtins.inc"
    ;
    for (auto &c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return names.find(" " + name + " ") != std::string::npos;
}

const char *parameter_name(const void *param) {
    const auto &name = at<std::string>(param);
    if (name.empty() || name.size() > 4095 || name.find('\0') != std::string::npos)
        throw std::runtime_error("invalid table parameter name");
    return name.c_str();
}

uint64_t parameter(Module &m, Function &fn, const void *logical) {
    auto declared = copy_type(logical);
    const bool list_any = declared.id() == 101 && declared.alias().empty() &&
                          !declared.has_extension() && is_any(declared.child());
    uint64_t type = is_any(declared) || list_any ? IB_ANY : read_type(m, logical);
    fn.args.push_back(type);
    fn.declared.push_back(logical);
    return type;
}

// A trailing **kwargs receives only supplied options. Reserve the limited
// argument slots for canonical names first, then add their aliases.
void options(Module &m, Function &fn, const void *raw) {
    const auto *schema = at<const void *>(raw, layout::signature + layout::typed_kwargs);
    if (!schema) return m.skip(fn.name, "untyped keyword options are unavailable");
    auto entries = array(schema, 0);
    size_t count = entries.count(layout::option_size);
    const auto first = fn.args.size();
    auto add_slot = [&](const char *name) {
        fn.table.options |= UINT64_C(1) << fn.names.size();
        fn.table.base.optional |= UINT64_C(1) << fn.names.size();
        fn.names.push_back(name);
        fn.defaults.push_back(nullptr);
    };
    for (size_t i = 0; i < count; ++i) {
        const auto *entry = entries.element(i, layout::option_size);
        const char *name = parameter_name(entry);
        size_t shapes = m.shapes.size(), fields = m.fields.size();
        try {
            if (fn.args.size() == IB_MAX_DYNAMIC_ARGS)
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
            if (fn.args.size() == IB_MAX_DYNAMIC_ARGS)
                return m.skip(fn.name, "too many parameters for keyword aliases");
            auto *name = parameter_name(aliases.element(j, sizeof(std::string)));
            // Reuse the declaration so binding can recover the canonical
            // option even for ANY and nested types.
            fn.args.push_back(fn.args[i]);
            fn.declared.push_back(fn.declared[i]);
            add_slot(name);
        }
    }
}

void parameters(Module &m, Function &fn, const void *raw, const void *&varargs) {
    bool table = fn.desc.kind == IB_TABLE;
    auto params = array(raw, layout::signature);
    size_t count = params.count(layout::parameter_size);
    auto last = [&] { return params.element(count - 1, layout::parameter_size); };
    bool kwargs = count && at<uint8_t>(last(), layout::parameter_kind) == layout::kwargs;
    if (kwargs && (table || fn.desc.kind == IB_SCALAR)) {
        if (!table) m.skip(fn.name, "scalar keyword arguments are unavailable");
        --count;
    }
    if (fn.desc.kind == IB_SCALAR && count && at<uint8_t>(last(), layout::parameter_kind) == layout::varargs) {
        varargs = &at<const void *>(last(), layout::parameter_type);
        --count;
    }
    if (count > (table ? IB_MAX_DYNAMIC_ARGS : IB_MAX_ARGS))
        throw std::runtime_error("too many parameters");
    for (size_t i = 0; i < count; ++i) {
        const void *param = params.element(i, layout::parameter_size);
        auto kind = at<uint8_t>(param, layout::parameter_kind);
        if (kind != layout::positional && kind != layout::standard && kind != layout::keyword)
            throw std::runtime_error("unsupported variadic parameter");
        const void *value = at<const void *>(param, layout::default_value);
        if (!table && kind == layout::keyword)
            throw std::runtime_error("named-only parameters require a table function");
        auto type = parameter(m, fn, &at<const void *>(param, layout::parameter_type));
        if (fn.desc.kind == IB_AGGREGATE) {
            if (value) throw std::runtime_error("unsupported aggregate parameter default");
            continue;
        }
        if (value) {
            // ANY defaults retain their own value type, including typed NULL.
            // A concrete default must already satisfy the declaration.
            if (type != IB_ANY && !at<uint8_t>(value, 8) &&
                !(copy_type(value) == copy_type(fn.declared.back())))
                throw std::runtime_error("parameter default requires a cast");
            if (table) fn.table.base.optional |= UINT64_C(1) << i;
            else if (type == IB_ANY) {
                Module schema;
                read_type(schema, value);
                if (logical_id(fn.declared.back()) == 101 && logical_id(value) != 101)
                    throw std::runtime_error("expected a LIST default");
            }
        }
        fn.defaults.push_back(value);
        if (!table) continue;
        if (kind != layout::keyword) {
            if (fn.table.base.positional != i) throw std::runtime_error("positional parameter after keyword");
            ++fn.table.base.positional;
        }
        fn.names.push_back(kind == layout::positional ? nullptr : parameter_name(param));
    }
    if (table && kwargs) options(m, fn, raw);
    if (table) {
        // A repeated public name would invalidate the whole module in the
        // host. Reject only this definition, leaving its siblings usable.
        std::unordered_set<std::string> names;
        for (auto name : fn.names)
            if (name && !names.emplace(type_key(name)).second)
                throw std::runtime_error(std::string("duplicate table parameter ") + name);
        fn.table.base.names = fn.names.data();
    }
}

void describe(Module &m, Function &fn, const void *&varargs) {
    const void *raw = fn.definition.get();
    if (!raw) throw std::runtime_error("missing function definition");
    parameters(m, fn, raw, varargs);
    if (fn.desc.kind == IB_TABLE) {
        register_table(m, fn, raw);
        return;
    }
    auto handling = at<uint8_t>(raw, layout::properties + layout::null_handling);
    if (handling > 1) throw std::runtime_error("unknown null handling");
    if (handling) fn.desc.flags |= IB_CALLED_ON_NULL;
    auto stability = at<uint8_t>(raw, layout::properties);
    if (fn.desc.kind == IB_SCALAR) {
        // Bind and local state have invocation scope. A query-stable
        // function could observe different values in separate batches.
        if (stability > 1) throw std::runtime_error("unsupported scalar statement stability");
        if (stability) fn.desc.flags |= IB_VOLATILE;
        register_scalar(m, fn, raw);
    } else {
        if (stability) throw std::runtime_error("volatile aggregate");
        fn.desc.result = read_type(m, &at<const void *>(raw, layout::signature + layout::result));
        register_aggregate(m, fn, raw);
    }
}

// Opaque aliases can erase to the same host signature. Prefer a plain
// storage overload. Without one, two different encodings are ambiguous.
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
            if (shape.kind == IB_STRUCT) name = folded(std::move(name));
            fields.emplace_back(std::move(name), key(m, field.type));
        }
        auto id = shapes.emplace(std::make_pair(shape.kind, std::move(fields)),
                                 ib_nested_type_id(shapes.size())).first->second;
        normalized.emplace(tag, id);
        return id;
    }
};

Key signature(const Function &fn, InputTypes &types) {
    size_t positional = fn.desc.kind == IB_TABLE ? fn.table.base.positional : fn.args.size();
    Key key;
    for (size_t i = 0; i < fn.args.size(); ++i)
        key.emplace_back(i < positional ? std::string{} : folded(fn.names[i]), types.key(*fn.module, fn.args[i]));
    std::sort(key.begin() + positional, key.end());
    return key;
}
}

void publish(Module &m, uint8_t catalog_type, const std::string &name, const std::vector<Definition> &overloads) {
    uint64_t kind;
    switch (catalog_type) {
    case layout::scalar: kind = IB_SCALAR; break;
    case layout::aggregate: kind = IB_AGGREGATE; break;
    case layout::table: kind = IB_TABLE; break;
    default: return m.skip(name, "unsupported catalog entry");
    }
    if (!identifier(name)) return m.skip(name, "unsupported function name");
    if (builtin(name)) return m.skip(name, "conflicts with an Iceblood built-in");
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
    for (const auto &definition : overloads) {
        auto fn = std::make_unique<Function>();
        fn->module = &m;
        fn->name = name;
        fn->desc.kind = kind;
        fn->definition = definition;
        size_t shapes = m.shapes.size(), fields = m.fields.size();
        const void *varargs = nullptr;
        try {
            describe(m, *fn, varargs);
        } catch (const std::runtime_error &err) {
            m.shapes.resize(shapes);
            m.fields.resize(fields);
            m.skip(name, err.what());
            continue;
        }
        // The host binds exact arities. Each omitted suffix is a separate
        // candidate with the same ambiguity rules as a declared overload.
        // Only the full package signature reaches its bind and execute hooks.
        if (kind == IB_SCALAR && !fn->defaults.empty() && fn->defaults.back()) {
            auto full = std::make_shared<Function>(*fn);
            for (size_t n = fn->args.size(); n && fn->defaults[n - 1]; --n) {
                auto shorter = std::make_unique<Function>(*fn);
                shorter->args.resize(n - 1);
                shorter->declared.resize(n - 1);
                shorter->data = full;
                consider(std::move(shorter));
            }
        }
        if (varargs && fn->args.size() < IB_MAX_ARGS) {
            // A zero-length tail uses the unmodified positional prefix.
            // Repeated arguments share the tail declaration, but each ANY
            // takes its own concrete type from the call.
            auto expanded = *fn;
            auto before = m.shapes.size();
            try {
                parameter(m, expanded, varargs);
            } catch (const std::runtime_error &err) {
                m.shapes.resize(before);
                m.fields.resize(before);
                m.skip(name, std::string("unsupported variadic arguments: ") + err.what());
                consider(std::move(fn));
                continue;
            }
            for (;;) {
                consider(std::make_unique<Function>(expanded));
                if (expanded.args.size() == IB_MAX_ARGS) break;
                expanded.args.push_back(expanded.args.back());
                expanded.declared.push_back(varargs);
            }
        }
        consider(std::move(fn));
    }
    for (auto &entry : candidates) {
        auto &choice = entry.second;
        if (choice.ambiguous) m.skip(name, "indistinguishable C++ overloads");
        else m.add(std::move(choice.fn));
    }
}
}
