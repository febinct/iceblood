// An extension supplies its own MacroFunction vtable, owns its parsed trees,
// and destroys the registration before the host fetches the definitions.
#include "catalog.hpp"
#include "types.hpp"
#include <cassert>
#include <optional>

using namespace ibcpp;
namespace {
struct Column {
    char prefix[9]{};
    uint8_t expression_class = 4;
    char rest[46]{};
    std::vector<std::string> path{"x"};
};
static_assert(offsetof(Column, path) == 56);

struct Macro {
    uint8_t type = 2;
    std::vector<Column *> parameters;
    std::vector<std::pair<std::string, void *>> defaults;
    std::unordered_map<std::string, size_t> indexes;
    std::vector<LogicalType> types;
    const std::string *body = nullptr;

    virtual ~Macro() = default;
    virtual std::unique_ptr<Macro> copy() const { return std::make_unique<Macro>(*this); }
    virtual std::string sql() const {
        assert(types.size() == parameters.size());
        if (types.size()) assert(types[0].id() == (type == 1 ? 13 : 2));
        return *body;
    }
};
struct Create {
    char prefix[9]{};
    uint8_t kind = 30, conflict = 0;
    char rest[253]{};
    std::vector<std::string> path{"main", "m\"ix"};
    std::string empty, alias;
    std::vector<std::string> descriptions;
    std::vector<Macro *> forms;
};
static_assert(offsetof(Create, forms) == 376);

struct Transaction { uint64_t words[5]; };
struct Lookup { uint8_t kind; std::vector<std::string> path; };
template<class T> T method(void *p, size_t slot) { return at<T>(at<void *>(p), slot * sizeof(void *)); }

template<bool patch> void install(void *loader) {
    auto *db = at<void *>(loader);
    auto *manager = at<void *>(db, patch ? 1712 : 1656);
    auto *catalog = at<void *>(at<void *>(manager, 8), 392);
    auto find = method<void *(*)(void *, Transaction, const Lookup &, uint8_t)>(catalog, 9);
    auto *schema = find(catalog, {}, {2, {"main"}}, 0);
    auto create = method<void *(*)(void *, Transaction, Create &)>(schema, patch ? 22 : 21);

    Column x, y;
    y.path = {"y"};
    Macro zero, one;
    std::string a = "() AS (42)", b = "(x, y := 'a;b') AS (concat(x, y))";
    zero.body = &a;
    one.body = &b;
    one.parameters = {&x, &y};
    one.defaults.emplace_back("Y", &b);
    Create info;
    info.forms = {&zero, &one};
    info.conflict = 3; // ALTER_ON_CONFLICT still creates a new name
    create(schema, {}, info);
    assert(one.types.empty()); // filling in UNKNOWN did not mutate the registration
    info.path.back() = "M\"IX";
    info.forms = {&zero};
    try {
        create(schema, {}, info);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::string(e.what()) == "cannot alter existing C++ macro: M\"IX");
    }
    info.conflict = 1;
    create(schema, {}, info); // ignored

    info.kind = 31;
    info.conflict = 3;
    one.type = 1;
    one.defaults.clear();
    one.parameters.pop_back();
    one.types.push_back(make_type(connection_module(db), IB_INTEGER));
    b = "(x INTEGER) AS TABLE (SELECT x)";
    info.forms = {&one};
    create(schema, {}, info);
    info.conflict = 2;
    b = "(x INTEGER) AS TABLE (SELECT x AS n)";
    create(schema, {}, info); // replace the table only

    // These groups have no valid expansion. Neither should corrupt a sibling.
    info.path.back() = "ambiguous";
    info.forms = {&one, &one};
    create(schema, {}, info);
    info.path.back() = "bad_separator";
    b += '\0';
    b += "create macro injected() as (1)";
    info.forms = {&one};
    create(schema, {}, info);
}

std::optional<std::string> invoke(const ib_function &fn, const std::string &action) {
    ib_string args[] = {{action.data(), action.size()}, {"", 0}, {"", 0}}, result{};
    uint8_t valid = 1, present = 0;
    ib_vector in[] = {{IB_VARCHAR, args, &valid}, {IB_VARCHAR, args + 1, &valid}, {IB_VARCHAR, args + 2, &valid}};
    ib_vector out{IB_VARCHAR, &result, &present};
    char error[IB_ERROR_SIZE]{};
    ib_call call{1, 3, in, &out, nullptr, nullptr, fn.user, error, nullptr, nullptr};
    assert(fn.scalar(&call));
    std::optional<std::string> value;
    if (present) value.emplace(result.data, result.size);
    if (call.release) call.release(call.owner);
    return value;
}

template<bool patch> void test() {
    Module m;
    m.version = patch ? "v2.0.1" : "v2.0.0";
    m.name = "macro_test";
    load_catalog(m, install<patch>);
    size_t found = 0;
    for (const auto &fn : m.functions) {
        if (fn->desc.kind != IB_HOOK || fn->name != "macro") continue;
        ++found;
        assert(fn->desc.flags == IB_QUALIFY_ON_CONFLICT);
        assert(!invoke(fn->desc, "unknown"));
        std::string expected = "create macro \"m\"\"ix\" () AS (42), (x, y := 'a;b') AS (concat(x, y))";
        expected += '\0';
        expected += "create macro \"M\"\"IX\" (x INTEGER) AS TABLE (SELECT x AS n)";
        assert(invoke(fn->desc, "list") == expected);
    }
    assert(found == 1);
}
}
int main() {
    test<false>();
    test<true>();
}
