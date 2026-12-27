#include "macros.hpp"
#include "aliases.hpp"
#include "hooks.hpp"
#include "registration.hpp"
#include <map>
#include <set>

namespace ibcpp {
namespace {
enum class Conflict : uint8_t { error, ignore, replace, alter };
constexpr uint8_t scalar_macro = 30, table_macro = 31;
constexpr size_t max_sql = 16u << 20;

// DuckDB 2.0.0 and 2.0.1, libstdc++. The default map stores the entries
// in insertion order followed by an unordered_map of their positions.
struct Macro {
    void **methods;
    uint8_t type;
    std::vector<void *> parameters;
    std::vector<std::pair<std::string, void *>> defaults;
    std::byte positions[56];
    std::vector<LogicalType> types;
    void *body;
};
static_assert(offsetof(Macro, types) == 120 && offsetof(Macro, body) == 144);
struct Macros {
    std::map<std::pair<uint8_t, std::string>, std::string> entries;
    size_t bytes = 0;
};

std::string definition(const Macro &macro, bool table) {
    if (!macro.methods || !macro.body || macro.type != (table ? 1 : 2) || macro.parameters.size() > 65535 ||
        macro.defaults.size() > macro.parameters.size() || macro.types.size() > macro.parameters.size())
        throw std::runtime_error("invalid C++ macro declaration");
    for (const auto &type : macro.types)
        if (!type.info) throw std::runtime_error("missing C++ macro parameter type");
    std::set<std::string> names;
    for (auto *param : macro.parameters) {
        // BaseExpression::expression_class and ColumnRefExpression::column_names.
        if (!param || at<uint8_t>(param, 9) != 4)
            throw std::runtime_error("invalid C++ macro parameter");
        const auto &path = at<std::vector<std::string>>(param, 56);
        if (path.size() != 1 || path.front().empty() || !names.insert(type_key(path.front())).second)
            throw std::runtime_error("invalid C++ macro parameter name");
    }
    for (const auto &item : macro.defaults) {
        if (!item.second || !names.erase(type_key(item.first)))
            throw std::runtime_error("unmatched C++ macro default");
    }

    // The package's MacroFunction::ToSQL quotes identifiers and defaults,
    // removes internal qualifiers, and renders the expression or query.
    // It indexes types unconditionally, but programmatic registrations
    // can omit untyped parameters. Complete a private Copy in that case.
    using Owned = std::unique_ptr<void, Destroy>;
    Owned copy;
    const Macro *source = &macro;
    if (macro.types.size() < macro.parameters.size()) {
        copy = at<Owned (*)(const Macro *)>(macro.methods, 2 * sizeof(void *))(&macro);
        auto *complete = static_cast<Macro *>(copy.get());
        if (!complete) throw std::runtime_error("missing C++ macro copy");
        complete->types.resize(macro.parameters.size(), unknown_type());
        source = complete;
    }
    auto sql = at<std::string (*)(const Macro *)>(source->methods, 3 * sizeof(void *))(source);
    if (sql.empty() || sql.size() > max_sql || sql.find('\0') != std::string::npos)
        throw std::runtime_error("invalid C++ macro SQL");
    return sql;
}

bool valid_macro(uint8_t kind, const std::string &name, void *info) {
    return (kind == scalar_macro || kind == table_macro) && info && !name.empty() &&
           name.size() <= 4095 && name.find('\0') == std::string::npos;
}
}

std::string macro_statement(uint8_t kind, const std::string &name, void *info) {
    if (!valid_macro(kind, name, info)) throw std::runtime_error("invalid C++ macro registration");
    const auto &forms = at<std::vector<const Macro *>>(info, layout::function_set);
    if (forms.empty() || forms.size() > 65535) throw std::runtime_error("invalid C++ macro overload count");
    std::string sql = "create macro \"";
    for (char ch : name) {
        if (ch == '"') sql += '"';
        sql += ch;
    }
    sql += "\" ";
    std::set<size_t> arities;
    for (auto *form : forms) {
        if (!form) throw std::runtime_error("missing C++ macro overload");
        // Session macros expand before binding, when argument types are unavailable.
        if (!arities.insert(form->parameters.size()).second)
            throw std::runtime_error("cannot resolve C++ macro overloads of the same arity");
        if (arities.size() > 1) sql += ", ";
        sql += definition(*form, kind == table_macro);
        if (sql.size() > max_sql) throw std::runtime_error("C++ macro SQL too large");
    }
    return sql;
}

bool capture_macro(Module &m, uint8_t kind, const std::string &name, void *info) {
    if (!valid_macro(kind, name, info)) return false;
    if (!m.macro_state) m.macro_state = std::make_shared<Macros>();
    auto &macros = *static_cast<Macros *>(m.macro_state.get());
    auto key = std::make_pair(kind, type_key(name));
    auto conflict = at<Conflict>(info, 10);
    if (conflict > Conflict::alter) return false;
    if (macros.entries.count(key)) {
        if (conflict == Conflict::error) throw std::runtime_error("C++ macro already exists: " + name);
        if (conflict == Conflict::ignore) return true;
        // ALTER_ON_CONFLICT creates the first declaration. CreateMacroInfo
        // has no GetAlterInfo to merge a subsequent one into it.
        if (conflict == Conflict::alter) throw std::runtime_error("cannot alter existing C++ macro: " + name);
    }
    // CreateMacroInfo and its expression trees are borrowed only during
    // registration. Retain the text, never an extension-owned pointer.
    auto &sql = macros.entries[key];
    if (!sql.empty()) macros.bytes -= sql.size() + 1;
    try {
        sql = macro_statement(kind, name, info);
        if (sql.size() + 1 > max_sql - macros.bytes) throw std::runtime_error("C++ macro catalog too large");
        macros.bytes += sql.size() + 1;
    } catch (const std::exception &e) {
        sql.clear();
        m.skip(name, e.what());
    }
    return true;
}

void publish_macros(Module &m) {
    if (!m.macro_state) return;
    const auto &macros = *static_cast<Macros *>(m.macro_state.get());
    std::string list;
    list.reserve(macros.bytes);
    for (const auto &item : macros.entries) {
        if (item.second.empty()) continue;
        // A NUL frames exactly one definition group for parse_keeping.
        // SQL punctuation in the body cannot split or add a group.
        if (!list.empty()) list += '\0';
        list += item.second;
    }
    m.macro_state.reset();
    if (list.empty()) return;
    add_hook(m, "macro", [list = std::move(list)](const std::string &action, const std::string &key,
                                                  const std::string &payload) -> std::optional<std::string> {
        if (action != "list" || !key.empty() || !payload.empty()) return std::nullopt;
        return list;
    });
}
}
