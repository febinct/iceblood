// Standalone producer of the Linux libstdc++ 2.0.1 extension ABI. No adapter or
// engine headers. Only the fields this fixture uses have names.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using Index = uint64_t;
using Number = int64_t;
using Names = std::vector<std::string>;

struct TypeInfo {
    void *vptr = nullptr;
    uint8_t kind = 0, id, physical, immortal = 1;
    mutable uint32_t refs = 0;
    std::string alias;
    void *extension = nullptr;
    TypeInfo(uint8_t id, uint8_t physical, std::string alias = {})
        : id(id), physical(physical), alias(std::move(alias)) {}
};
using Type = const TypeInfo *;
const TypeInfo bigint(14, 9), varchar(25, 200), table(103, 255), any(3, 255);
const TypeInfo distance(14, 9, "distance"), duration(14, 9, "duration");
struct ListInfo : TypeInfo {
    Type child;
    explicit ListInfo(Type child = &any, uint8_t id = 101) : TypeInfo(id, 23), child(child) { kind = 4; }
};
const ListInfo any_list;
struct StructInfo : TypeInfo {
    std::vector<std::pair<std::string, Type>> fields;
    StructInfo(const char *name, Type type) : TypeInfo(100, 24), fields{{name, type}} { kind = 5; }
};
const StructInfo plain_inner("x", &bigint), aliased_inner("X", &distance);
const StructInfo plain_outer("outer_field", &plain_inner), aliased_outer("outer_field", &aliased_inner);

struct Validity {
    Index *bits;
    std::shared_ptr<void> owner;
    Index capacity;

    bool valid(Index i) const {
        return !bits || (bits[i / 64] & (Index(1) << (i % 64)));
    }
    void invalidate(Index i) {
        if (!bits) {
            auto storage = std::make_shared<std::vector<Index>>(32, ~Index(0));
            bits = storage->data();
            owner = storage;
            capacity = 2048;
        }
        bits[i / 64] &= ~(Index(1) << (i % 64));
    }
};

struct Buffer {
    virtual ~Buffer() = default;
    virtual void *data() = 0;
    virtual Index capacity() const = 0;
    virtual void resize(Index) = 0;
    virtual Validity &mask() = 0;
    virtual const Validity &mask() const = 0;
    virtual void set_size(Index) = 0;
    std::weak_ptr<Buffer> self;
    uint8_t encoding;
};

struct Vector {
    Type type;
    std::shared_ptr<Buffer> buffer;
    Index row(Index i) const { return buffer->encoding == 2 ? 0 : i; }
    bool valid(Index i) const { return buffer->mask().valid(row(i)); }
    template<class T> T &get(Index i) { return static_cast<T *>(buffer->data())[row(i)]; }
};

struct Chunk {
    std::vector<Vector> columns;
    Index count;
};

struct Parameter {
    std::string name = "col0";
    Type type = &bigint;
    std::shared_ptr<void> fallback;
    uint8_t kind = 0, named = 0;
};

struct Signature {
    void *vptr = nullptr;
    std::string name;
    std::string extra;
    Names qualified;
    char reserved[32]{};
    std::vector<Parameter> parameters{Parameter{}};
    std::shared_ptr<void> kwargs;
    Type result = &bigint;
};

struct State {
    Number n;
    explicit State(Number n);
    virtual ~State();
};
using Owner = std::unique_ptr<State>;
struct ExpressionState;
using Callback = std::function<void(Chunk &, ExpressionState &, Vector &)>;
struct Rewrite;
struct ModifiedDatabases;
struct Expression;
struct Scalar {
    Signature signature;
    uint8_t stability = 0, special = 0, errors = 0, collation = 0, capture = 0, names = 0, ordered = 0;
    Callback execute;
    void *select = nullptr;
    void (*resolve)(void *) = nullptr;
    Owner (*bind)(void *);
    Owner (*init)(void *, const void *, State *);
    void *statistics = nullptr, *lambda = nullptr;
    std::unique_ptr<Expression> (*bind_expression)(Rewrite &) = nullptr;
    void (*modified_databases)(void *, ModifiedDatabases &) = nullptr;
    char reserved[56]{};
    std::shared_ptr<void> info;
    std::vector<uint8_t> argument_properties;
};

struct StateInput {
    void *bound;
    void *data;
    void check() const {
        if (!bound || data) throw std::runtime_error("bad aggregate state input");
    }
};
struct AggregateInput : StateInput {
    void *arena;
    uint8_t combine_mode;
    void *clustered, *multiplicities;
    void check() const {
        StateInput::check();
        if (!arena || combine_mode != 1 || clustered || multiplicities)
            throw std::runtime_error("bad aggregate callback input");
    }
};
struct Aggregate {
    Signature signature;
    char properties[16]{};
    Index (*size)(StateInput &);
    void (*init)(StateInput &, void **, Index);
    void (*update)(Vector *, AggregateInput &, Index, Vector &, Index);
    void (*combine)(Vector &, Vector &, AggregateInput &, Index);
    void (*finalize)(Vector &, void *, Vector &, Index, Index);
    char reserved[40]{};
    Owner (*bind)(void *) = nullptr;
    void *unbind = nullptr;
    void (*destroy)(Vector &, void *, Index);
    char tail[80]{};
    std::shared_ptr<void> info;
};

struct Value {
    Type type;
    bool is_null;
    Number number;
    char reserved[24];
};
struct BoundTable;
struct BindInput {
    std::vector<Value> *arguments;
    std::vector<std::pair<std::string, Value>> *named;
    std::vector<Type> *input_types;
    Names *input_names;
    void *info, *binder;
    BoundTable *function;
};
struct InitInput { State *bind; std::vector<Index> columns; };
struct ScanInput { State *bind, *local, *global; };

struct TableRef;
struct LogicalOperator;
struct Table {
    Signature signature;
    Owner (*bind)(void *, BindInput &, std::vector<Type> &, Names &);
    std::unique_ptr<TableRef> (*replace)(void *, BindInput &) = nullptr;
    std::unique_ptr<LogicalOperator> (*bind_operator)(void *, BindInput &, Index, Names &) = nullptr;
    Owner (*global)(void *, InitInput &);
    Owner (*local)(void *, InitInput &, State *);
    void (*scan)(void *, ScanInput &, Chunk &);
    uint8_t (*in_out)(void *, ScanInput &, Chunk &, Chunk &);
    uint8_t (*in_out_final)(void *, ScanInput &, Chunk &) = nullptr;
    char reserved_after_scan[224]{};
    std::shared_ptr<void> info;
    char tail[16]{};
};

struct BoundTable {
    decltype(Table::bind) bind;
    void *replace, *bind_operator;
    decltype(Table::global) global;
    decltype(Table::local) local;
    decltype(Table::scan) scan;
    decltype(Table::in_out) in_out;
    decltype(Table::in_out_final) in_out_final;
    char reserved[256];
    Names path;
    char suffix[64];
    std::vector<Type> arguments;
};
static_assert(offsetof(BoundTable, path) == 320 && offsetof(BoundTable, arguments) == 408);

struct Create {
    char prefix[9]{};
    uint8_t kind;
    char reserved[254]{};
    Names path;
    char padding[88]{};
    std::string name;
    std::vector<std::shared_ptr<const void>> functions;
};
static_assert(sizeof(Parameter) == 64 && sizeof(Signature) == 176 && sizeof(Create) == 432);
static_assert(sizeof(Scalar) == 376 && sizeof(Aggregate) == 392 && sizeof(Table) == 496);
static_assert(sizeof(Value) == 48 && sizeof(Vector) == 24);

struct Transaction { Index fields[5]{}; };
struct Lookup { uint8_t kind = 2; Names path{"main"}; };

void *pointer(const void *object, size_t offset) {
    void *result;
    std::memcpy(&result, static_cast<const char *>(object) + offset, sizeof(result));
    if (!result) throw std::runtime_error("missing catalog pointer");
    return result;
}

struct Schema {
    void *entry;
    bool legacy;
    explicit Schema(void *loader, bool legacy = false) : legacy(legacy) {
        auto manager = pointer(pointer(loader, 0), legacy ? 1656 : 1712);
        auto catalog = pointer(pointer(manager, 8), 392);
        using Find = void *(*)(void *, Transaction, const Lookup &, uint8_t);
        auto find = reinterpret_cast<Find>(pointer(pointer(catalog, 0), 9 * sizeof(void *)));
        entry = find(catalog, {}, Lookup{}, 0);
        if (!entry) throw std::runtime_error("missing main schema");
        if (find(catalog, {}, Lookup{2, {"absent"}}, 1))
            throw std::runtime_error("unexpected schema");
    }
    void check_catalog() const {
        struct Entry { char prefix[32]; std::string name; };
        using Find = Entry *(*)(void *, Transaction, const Lookup &);
        using Visit = std::function<void(Entry &)>;
        using Scan = void (*)(void *, uint8_t, const Visit &);
        auto methods = pointer(entry, 0);
        auto find = reinterpret_cast<Find>(pointer(methods, (legacy ? 31 : 32) * sizeof(void *)));
        auto scan = reinterpret_cast<Scan>(pointer(methods, 19 * sizeof(void *)));
        auto shift = find(entry, {}, Lookup{26, {"cpp_shift"}});
        if (!shift || shift->name != "cpp_shift" || find(entry, {}, Lookup{26, {"absent"}}))
            throw std::runtime_error("bad scalar catalog lookup");
        // A package can append overloads to an existing function set.
        auto &overloads = *reinterpret_cast<std::vector<std::shared_ptr<const void>> *>(
            reinterpret_cast<char *>(shift) + 416);
        auto late = std::make_shared<Scalar>();
        late->signature.name = "cpp_shift";
        late->signature.parameters.clear();
        late->execute = [](Chunk &input, ExpressionState &, Vector &out) {
            for (Index i = 0; i < input.count; ++i) out.get<Number>(i) = 37;
        };
        overloads.push_back(std::move(late));
        int seen = 0;
        scan(entry, 26, [&](Entry &item) { seen += &item == shift; });
        if (seen != 1) throw std::runtime_error("bad scalar catalog scan");
    }
    template<class... T> void add(uint8_t kind, const char *name, std::shared_ptr<T>... function) {
        ((function->signature.name = name, function->signature.qualified = {name}), ...);
        Create info{};
        info.kind = kind;
        info.path = {"main", name};
        info.name = name;
        if (info.name == "/" || info.name == "<=>") info.reserved[0] = 3; // ALTER an existing overload set.
        (info.functions.emplace_back(std::move(function)), ...);
        using Register = void *(*)(void *, Transaction, Create &);
        auto slot = (kind == 25 ? 26 : 22) - legacy;
        auto create = reinterpret_cast<Register>(pointer(pointer(entry, 0), slot * sizeof(void *)));
        create(entry, {}, info);
    }
};

// The registration's last reference goes away when add returns. The adapter
// must retain the captured object until shutdown and release it before unload.
struct Counts {
    int live = 0, initialized = 0, combined = 0, opened = 0;
    int table_states = 0, scans = 0;
    ~Counts() {
        std::fprintf(stderr, "cpp close: %d live, %d initialized, %d combined, %d opened\n",
                     live, initialized, combined, opened);
    }
} counts;

State::State(Number n) : n(n) { ++counts.live; }
State::~State() { --counts.live; }

// Check both the bound signature and the child expression, including the
// Value inside a constant. References carry the type without a Value.
Type argument(void *input) {
    auto *child = static_cast<const uint8_t *>(static_cast<std::vector<void *> *>(pointer(input, 16))->at(0));
    auto *simple = static_cast<char *>(pointer(input, 8));
    Type type = reinterpret_cast<const std::vector<Type> *>(simple + 88)->at(0);
    auto result = static_cast<Type>(pointer(child, 56));
    if (type->id == any.id || type->id != result->id || type->alias != result->alias)
        throw std::runtime_error("incorrect bound argument type");
    if (child[9] == 31) {
        auto &literal = *reinterpret_cast<const Value *>(child + 72);
        if (type->id != literal.type->id || type->alias != literal.type->alias)
            throw std::runtime_error("incorrect literal type");
    }
    return type;
}

struct Pragma;
struct PragmaArgs {
    std::vector<Value> values;
    std::vector<std::pair<std::string, Value>> named;
    char index[56];
    const Pragma *function;
};
struct Pragma {
    Signature signature;
    uint8_t type = 1;
    std::string (*query)(void *, const PragmaArgs &) = nullptr;
    void (*execute)(void *, const PragmaArgs &) = nullptr;
    std::shared_ptr<Number> info;
};
static_assert(sizeof(Pragma) == 216 && sizeof(PragmaArgs) == 112);

void pragmas(Schema &schema) {
    auto start = std::make_shared<Pragma>();
    start->signature.parameters.clear();
    start->type = 0;
    start->info = std::make_shared<Number>(0);
    start->execute = [](void *ctx, const PragmaArgs &args) {
        if (!ctx || !args.values.empty() || !args.named.empty()) throw std::runtime_error("bad PRAGMA statement");
        ++*args.function->info;
    };
    auto query = std::make_shared<Pragma>();
    query->info = start->info;
    query->signature.parameters = {{"n", &bigint, {}, 1, 1}, {"bias", &bigint,
        std::make_shared<Value>(Value{&bigint, false, 2, {}}), 3, 1}};
    query->query = [](void *ctx, const PragmaArgs &args) -> std::string {
        auto &n = args.values.at(0);
        auto &bias = args.named.at(0);
        if (!ctx || n.type->id != 14 || bias.first != "bias" || args.function->signature.name != "cpp_query")
            throw std::runtime_error("bad PRAGMA call");
        if (n.is_null) throw std::runtime_error("PRAGMA rejects NULL");
        if (n.number == -1) return "set threads = 1";
        if (n.number == -2) return "select 1; select 2";
        if (n.number == -3) return "select ?";
        return "select " + std::to_string(*args.function->info) + " + " + std::to_string(n.number) +
               " + " + std::to_string(bias.second.number);
    };
    auto text = std::make_shared<Pragma>();
    text->signature.parameters[0].type = &varchar;
    text->query = [](void *, const PragmaArgs &args) -> std::string {
        auto &v = args.values.at(0);
        if (v.type->id != 25 || v.is_null) throw std::runtime_error("bad PRAGMA text");
        auto *info = static_cast<const char *>(pointer(&v, 32));
        if (*reinterpret_cast<const std::string *>(info + 16) != "café:42") throw std::runtime_error("changed PRAGMA text");
        return "select getvariable('probe')";
    };
    static const ListInfo numbers(&bigint);
    static const StructInfo pair = [] {
        StructInfo entry("key", &varchar);
        entry.fields.emplace_back("value", &bigint);
        return entry;
    }();
    static const ListInfo checks(&pair, 102);
    auto nested = std::make_shared<Pragma>();
    nested->signature.parameters = {{"tables", &numbers, {}, 1, 1}, {"checks", &checks,
        std::make_shared<Value>(Value{&checks, true, 0, {}}), 3, 1}};
    nested->query = [](void *, const PragmaArgs &args) -> std::string {
        auto children = [](const Value &v, uint8_t id) -> const std::vector<Value> & {
            auto *info = static_cast<const char *>(pointer(&v, 32));
            if (v.is_null || v.type->id != id || !info || info[8] != 2)
                throw std::runtime_error("bad PRAGMA collection");
            return *reinterpret_cast<const std::vector<Value> *>(info + 16);
        };
        auto &values = children(args.values.at(0), 101);
        if (values.size() != 3 || !values.at(1).is_null || values.at(0).type->id != 14)
            throw std::runtime_error("bad PRAGMA list");
        auto &map = args.named.at(0).second;
        Number extra = map.is_null ? 0 : children(children(map, 102).at(0), 100).at(1).number;
        return "select " + std::to_string(values.at(0).number + values.at(2).number + extra);
    };
    schema.add(28, "cpp_nested_options", std::move(nested));
    schema.add(28, "cpp_start", std::move(start));
    schema.add(28, "cpp_query", std::move(query));
    schema.add(28, "cpp_label", std::move(text));
}

// A positional prefix, repeated tail and keyword-only multiplier.
// Inspect both bind-time names and the actual vector order at execution.
void weighted_arguments(Signature &sig) {
    auto fallback = std::make_shared<Value>(Value{&bigint, false, 2, {}});
    sig.parameters = {{"x", &bigint, {}, 1, 1}, {"args", &bigint, {}, 2, 1},
                      {"factor", &bigint, fallback, 3, 1}};
}

Owner check_weighted(void *input) {
    auto &names = *static_cast<Names *>(pointer(input, 24));
    auto *simple = static_cast<const char *>(pointer(input, 8));
    auto &named = *reinterpret_cast<const Names *>(simple + 120);
    if (names.size() < 2 || names.front() != "x" || names.back() != "factor" ||
        *reinterpret_cast<const Index *>(simple + 112) != names.size() - 1 || named != Names{"factor"})
        throw std::runtime_error("incorrect bound keyword names");
    for (Index i = 1; i + 1 < names.size(); ++i)
        if (!names[i].empty()) throw std::runtime_error("expected unnamed variadic input");
    auto &args = *static_cast<std::vector<void *> *>(pointer(input, 16));
    if (args.size() != names.size() || static_cast<const uint8_t *>(args.back())[9] != 31)
        throw std::runtime_error("expected constant multiplier");
    return {};
}

Number weighted(Vector *args, Index argc, Index row) {
    Number value = 0;
    for (Index i = 0; i + 1 < argc; ++i) value += args[i].get<Number>(row);
    return value * args[argc - 1].get<Number>(row);
}

void scalars(Schema &schema) {
    auto shift = std::make_shared<Scalar>();
    shift->special = 1;
    shift->bind = [](void *input) {
        // An independently allocated but equivalent result type is valid.
        static const TypeInfo same(14, 9);
        auto *simple = static_cast<char *>(pointer(input, 8));
        Type result = &same;
        std::memcpy(simple + 144, &result, sizeof(result));
        return std::make_unique<State>(1);
    };
    shift->init = [](void *, const void *expr, State *bound) {
        if (!bound || pointer(expr, 496) != bound)
            throw std::runtime_error("missing scalar bind data");
        return std::make_unique<State>(bound->n);
    };
    shift->execute = [delta = std::make_shared<State>(1)](Chunk &input, ExpressionState &state, Vector &out) {
        auto *local = static_cast<State *>(pointer(&state, 176));
        auto &arg = input.columns.at(0);
        if (input.count > 2048 || arg.type->id != bigint.id) throw std::runtime_error("bad scalar batch");
        for (Index i = 0; i < input.count; ++i) {
            auto n = arg.valid(i) ? arg.get<Number>(i) : 40;
            if (n == -123) throw std::runtime_error("scalar rejected -123");
            if (n == 3) out.buffer->mask().invalidate(i);
            else out.get<Number>(i) = n + delta->n + local->n;
        }
    };
    // The same callback registered twice remains one overload. The
    // built-in abs stays unqualified, read_text has only a table conflict.
    auto absolute = std::make_shared<Scalar>(*shift);
    schema.add(26, "AbS", absolute, absolute);
    schema.add(26, "read_text", std::make_shared<Scalar>(*shift));
    schema.add(26, "cpp_shift", std::move(shift));

    auto literal = std::make_shared<Scalar>();
    literal->signature.parameters.emplace_back().name = "col1";
    literal->bind = [](void *input) {
        auto &args = *static_cast<std::vector<void *> *>(pointer(input, 16));
        auto *first = static_cast<const uint8_t *>(args.at(0));
        auto *second = static_cast<const uint8_t *>(args.at(1));
        if (first[9] != 31) throw std::runtime_error("expected a bound constant");
        if (second[9] != 36) throw std::runtime_error("expected a column reference");
        const auto &value = *reinterpret_cast<const Value *>(first + 72);
        if (value.is_null || value.type->id != bigint.id) throw std::runtime_error("expected a BIGINT literal");
        return std::make_unique<State>(value.number);
    };
    literal->execute = [](Chunk &input, ExpressionState &state, Vector &out) {
        if (input.columns.at(0).buffer->encoding != 2 || input.columns.at(1).buffer->encoding != 0)
            throw std::runtime_error("incorrect scalar argument encoding");
        auto *bound = static_cast<State *>(pointer(pointer(&state, 8), 496));
        for (Index i = 0; i < input.count; ++i)
            out.get<Number>(i) = bound->n + input.columns.at(1).get<Number>(i);
    };
    schema.add(26, "cpp_literal", std::move(literal));

    auto text = std::make_shared<Scalar>();
    text->signature.parameters[0].type = text->signature.result = &varchar;
    text->execute = [](Chunk &input, ExpressionState &, Vector &out) {
        // A string slot holds inline bytes through 12 bytes, then a borrowed pointer.
        struct String { uint32_t length; char payload[12]; };
        auto &arg = input.columns.at(0);
        for (Index i = 0; i < input.count; ++i) {
            if (!arg.valid(i)) out.buffer->mask().invalidate(i);
            else out.get<String>(i) = arg.get<String>(i);
        }
    };
    schema.add(26, "cpp_text", std::move(text));

    auto polymorphic = std::make_shared<Scalar>();
    polymorphic->signature.parameters[0].type = &any;
    polymorphic->special = 1;
    polymorphic->bind = [](void *input) { return std::make_unique<State>(argument(input)->id); };
    polymorphic->execute = [](Chunk &input, ExpressionState &state, Vector &out) {
        auto *bind = static_cast<State *>(pointer(pointer(&state, 8), 496));
        auto &arg = input.columns.at(0);
        if (arg.type->id != bind->n) throw std::runtime_error("incorrect ANY vector type");
        for (Index i = 0; i < input.count; ++i)
            out.get<Number>(i) = arg.valid(i) ? bind->n : -bind->n;
    };
    auto optional = std::make_shared<Scalar>(*polymorphic);
    optional->signature.parameters[0].fallback = std::make_shared<Value>(Value{&any, true, 0, {}});
    schema.add(26, "cpp_optional_any", std::move(optional));
    auto exact = std::make_shared<Scalar>();
    exact->execute = [](Chunk &input, ExpressionState &, Vector &out) {
        for (Index i = 0; i < input.count; ++i) out.get<Number>(i) = 777;
    };
    auto alias = std::make_shared<Scalar>();
    alias->signature.parameters[0].type = alias->signature.result = &distance;
    alias->bind = [](void *input) -> Owner {
        if (argument(input)->alias != distance.alias) throw std::runtime_error("missing bound alias");
        return {};
    };
    alias->execute = [](Chunk &input, ExpressionState &, Vector &out) {
        auto &arg = input.columns.at(0);
        if (arg.type->alias != distance.alias || out.type->alias != distance.alias)
            throw std::runtime_error("missing vector alias");
        for (Index i = 0; i < input.count; ++i) out.get<Number>(i) = arg.get<Number>(i) + 1;
    };
    auto other = std::make_shared<Scalar>(*alias);
    other->signature.parameters[0].type = &duration;
    schema.add(26, "अनुवाद", std::make_shared<Scalar>(*alias));
    auto op = std::make_shared<Scalar>();
    op->signature.parameters[0].type = &distance;
    op->signature.parameters.emplace_back().name = "col1";
    op->execute = [](Chunk &in, ExpressionState &, Vector &out) {
        if (in.columns.at(0).type->alias != distance.alias) throw std::runtime_error("lost operator alias");
        for (Index i = 0; i < in.count; ++i)
            out.get<Number>(i) = in.columns[0].get<Number>(i) - in.columns[1].get<Number>(i);
    };
    for (auto name : {"->>", "<=>", "/", "<@", "**", "++"})
        schema.add(26, name, std::make_shared<Scalar>(*op));
    schema.add(26, "cpp_alias", std::make_shared<Scalar>(*alias));
    schema.add(26, "cpp_ambiguous", std::make_shared<Scalar>(*alias), std::move(other));
    auto lists = std::make_shared<Scalar>(*polymorphic);
    lists->signature.parameters[0].type = &any_list;
    schema.add(26, "cpp_lists", std::move(lists));
    schema.add(26, "cpp_any", std::move(alias), std::move(polymorphic), std::move(exact));

    auto nested = std::make_shared<Scalar>();
    nested->signature.parameters[0].type = &plain_outer;
    nested->execute = [](Chunk &input, ExpressionState &, Vector &out) {
        for (Index i = 0; i < input.count; ++i) out.get<Number>(i) = 1;
    };
    auto aliased = std::make_shared<Scalar>(*nested);
    aliased->signature.parameters[0].type = &aliased_outer;
    aliased->execute = [](Chunk &, ExpressionState &, Vector &) {
        throw std::runtime_error("selected ambiguous nested alias");
    };
    schema.add(26, "cpp_nested_choice", std::move(aliased), std::move(nested));

    auto scaled = std::make_shared<Scalar>();
    weighted_arguments(scaled->signature);
    scaled->bind = check_weighted;
    scaled->execute = [](Chunk &input, ExpressionState &, Vector &out) {
        for (Index i = 0; i < input.count; ++i)
            out.get<Number>(i) = weighted(input.columns.data(), input.columns.size(), i);
    };
    schema.add(26, "cpp_weighted", std::move(scaled));

    auto keywords = std::make_shared<Scalar>();
    keywords->signature.parameters = {{"options", &any, {}, 4, 1}};
    keywords->bind = [](void *input) -> Owner {
        auto &names = *static_cast<Names *>(pointer(input, 24));
        if (names != Names{"left_value", "right_value"}) throw std::runtime_error("missing keyword names");
        return {};
    };
    keywords->execute = [](Chunk &input, ExpressionState &, Vector &out) {
        for (Index i = 0; i < input.count; ++i)
            out.get<Number>(i) = input.columns.at(0).get<Number>(i) - input.columns.at(1).get<Number>(i);
    };
    auto captured = std::make_shared<Scalar>(*keywords);
    captured->capture = 1;
    schema.add(26, "cpp_capture", std::move(captured));
    schema.add(26, "cpp_keywords", std::move(keywords));

    auto named = std::make_shared<Scalar>();
    named->names = 1;
    named->bind = [](void *input) -> Owner {
        auto &children = *static_cast<std::vector<void *> *>(pointer(input, 16));
        auto child = static_cast<const char *>(children.at(0));
        auto &alias = *reinterpret_cast<const std::string *>(child + 16);
        if (alias != "Price" && alias != "(i + 1)") throw std::runtime_error("wrong argument name: " + alias);
        return std::make_unique<State>(alias == "Price" ? 10 : 20);
    };
    named->execute = [](Chunk &input, ExpressionState &state, Vector &out) {
        auto *expr = static_cast<const char *>(pointer(&state, 8));
        auto &alias = *reinterpret_cast<const std::string *>(expr + 16);
        auto *bound = static_cast<State *>(pointer(expr, 496));
        if (alias != "alpha" && alias != "beta") throw std::runtime_error("wrong result alias: " + alias);
        for (Index i = 0; i < input.count; ++i) out.get<Number>(i) = bound->n + (alias == "alpha" ? 1 : 2);
    };
    schema.add(26, "cpp_named", std::move(named));

    auto bad_bind = std::make_shared<Scalar>();
    bad_bind->bind = [](void *input) {
        auto *bound = static_cast<char *>(pointer(input, 32));
        Index no_arguments = 0;
        std::memcpy(bound + 312, &no_arguments, sizeof(no_arguments));
        return std::make_unique<State>(0);
    };
    schema.add(26, "cpp_bad_bind", std::move(bad_bind));

    auto next = std::make_shared<Scalar>();
    next->signature.parameters.clear();
    next->stability = 1;
    next->execute = [counter = std::make_shared<State>(0)](Chunk &input, ExpressionState &, Vector &out) {
        for (Index i = 0; i < input.count; ++i) out.get<Number>(i) = ++counter->n;
    };
    auto stable = std::make_shared<Scalar>(*next);
    stable->stability = 2;
    schema.add(26, "cpp_stable", std::move(stable));
    auto ordered = std::make_shared<Scalar>(*next);
    ordered->ordered = 1;
    schema.add(26, "cpp_ordered", std::move(ordered));
    schema.add(26, "cpp_next", std::move(next));
}

void aggregate(Schema &schema) {
    struct Total {
        Number sum = 0;
        bool seen = false;
        Total() { ++counts.live; ++counts.initialized; }
        ~Total() { --counts.live; }
    };
    auto total = std::make_shared<Aggregate>();
    total->size = [](StateInput &input) { input.check(); return sizeof(Total); };
    total->init = [](StateInput &input, void **states, Index n) {
        input.check();
        for (Index i = 0; i < n; ++i) new(states[i]) Total;
    };
    total->update = [](Vector *args, AggregateInput &input, Index argc, Vector &states, Index n) {
        input.check();
        if (argc != 1 || n > 2048) throw std::runtime_error("bad aggregate batch");
        for (Index i = 0; i < n; ++i) {
            if (!args[0].valid(i)) continue;
            auto x = args[0].get<Number>(i);
            if (x == -123) throw std::runtime_error("aggregate rejected -123");
            auto *state = states.get<Total *>(i);
            state->sum += x;
            state->seen = true;
        }
    };
    total->combine = [](Vector &from, Vector &to, AggregateInput &input, Index n) {
        input.check();
        for (Index i = 0; i < n; ++i) {
            auto *src = from.get<Total *>(i), *dst = to.get<Total *>(i);
            ++counts.combined;
            dst->sum += src->sum;
            dst->seen |= src->seen;
        }
    };
    total->finalize = [](Vector &states, void *, Vector &out, Index n, Index offset) {
        for (Index i = 0; i < n; ++i) {
            auto *state = states.get<Total *>(i);
            if (!state->seen) out.buffer->mask().invalidate(i + offset);
            else out.get<Number>(i + offset) = state->sum;
        }
    };
    total->destroy = [](Vector &states, void *, Index n) {
        for (Index i = 0; i < n; ++i) states.get<Total *>(i)->~Total();
    };
    schema.add(27, "max", std::make_shared<Aggregate>(*total));
    schema.add(27, "cpp_total", std::make_shared<Aggregate>(*total));

    auto draws = std::make_shared<Aggregate>(*total);
    draws->properties[0] = 1; // VOLATILE
    draws->properties[5] = 1; // requires_expression_names
    draws->bind = [](void *input) -> Owner {
        auto &children = *static_cast<std::vector<void *> *>(pointer(input, 16));
        auto child = static_cast<const char *>(children.at(0));
        if (*reinterpret_cast<const std::string *>(child + 16) != "i")
            throw std::runtime_error("wrong aggregate input name");
        return {};
    };
    draws->finalize = [](Vector &, void *, Vector &out, Index n, Index offset) {
        static Number next = 0;
        for (Index i = 0; i < n; ++i) out.get<Number>(i + offset) = ++next;
    };
    schema.add(27, "cpp_draw", std::move(draws));

    auto scaled = std::make_shared<Aggregate>(*total);
    weighted_arguments(scaled->signature);
    scaled->bind = check_weighted;
    scaled->update = [](Vector *args, AggregateInput &input, Index argc, Vector &states, Index n) {
        input.check();
        for (Index i = 0; i < n; ++i) {
            auto *state = states.get<Total *>(i);
            state->sum += weighted(args, argc, i);
            state->seen = true;
        }
    };
    schema.add(27, "cpp_weighted_sum", std::move(scaled));

    // Default C++ aggregates can inspect every input row, including NULLs.
    total->update = [](Vector *args, AggregateInput &input, Index, Vector &states, Index n) {
        input.check();
        for (Index i = 0; i < n; ++i) {
            auto *state = states.get<Total *>(i);
            state->sum += !args[0].valid(i);
            state->seen = true;
        }
    };
    schema.add(27, "cpp_nulls", std::make_shared<Aggregate>(*total));

    total->signature.parameters[0].type = &any;
    total->bind = [](void *input) -> Owner {
        argument(input);
        return {};
    };
    total->update = [](Vector *args, AggregateInput &input, Index, Vector &states, Index n) {
        input.check();
        for (Index i = 0; i < n; ++i) {
            auto *state = states.get<Total *>(i);
            if (args[0].valid(i)) state->sum += args[0].type->id;
            state->seen = true;
        }
    };
    total->finalize = [](Vector &states, void *input, Vector &out, Index n, Index offset) {
        auto *bound = static_cast<char *>(pointer(input, 0));
        auto type = reinterpret_cast<const std::vector<Type> *>(bound + 216 + 88)->at(0);
        for (Index i = 0; i < n; ++i) {
            auto *state = states.get<Total *>(i);
            out.get<Number>(offset + i) = state->seen ? state->sum : -Number(type->id);
        }
    };
    // The result is chosen by bind independently for each overload use.
    // "total" has no entry in the module's registered STRUCT descriptors.
    auto bound = std::make_shared<Aggregate>(*total);
    bound->signature.result = &any;
    bound->bind = [](void *input) -> Owner {
        static const StructInfo record("total", &bigint);
        Type type = argument(input);
        Type result = type->id == bigint.id ? &bigint : static_cast<Type>(&record);
        std::memcpy(static_cast<char *>(pointer(input, 8)) + 144, &result, sizeof(result));
        return {};
    };
    bound->finalize = [](Vector &states, void *, Vector &out, Index n, Index offset) {
        auto &target = out.type->id == 100 ? *static_cast<Vector *>(pointer(out.buffer.get(), 88)) : out;
        for (Index i = 0; i < n; ++i)
            target.get<Number>(offset + i) = states.get<Total *>(i)->sum;
    };
    schema.add(27, "cpp_bound_sum", std::move(bound));
    auto unresolved = std::make_shared<Aggregate>(*total);
    unresolved->signature.result = &any;
    schema.add(27, "cpp_unresolved_sum", std::move(unresolved));
    schema.add(27, "cpp_any_sum", std::move(total));
}

// The native test driver reads these events across the worker process boundary.
void trace() {
    if (auto path = std::getenv("CPP_FIXTURE_TRACE")) {
        if (auto file = std::fopen(path, "a")) {
            std::fprintf(file, "live=%d scans=%d\n", counts.table_states, counts.scans);
            std::fclose(file);
        }
    }
}

struct TableState : State {
    Number step;
    explicit TableState(Number n, Number step = 1) : State(n), step(step) { ++counts.table_states; trace(); }
    ~TableState() override { --counts.table_states; trace(); }
};

// A table family declares only a bind callback. Install the selected
// implementation on the private bound call, never on the declaration.
std::shared_ptr<Table> dispatcher(const std::shared_ptr<Table> &selected) {
    auto family = std::make_shared<Table>();
    family->signature = selected->signature;
    family->signature.parameters[0].type = &any;
    if (selected->scan) family->signature.parameters.push_back({"extra", &any, {}, 2, 0});
    family->info = std::make_shared<Table>(*selected);
    family->bind = [](void *client, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        auto &fn = *static_cast<Table *>(in.info);
        auto &bound = *in.function;
        auto &arg = in.arguments->at(0);
        if (bound.scan || bound.in_out || bound.arguments.at(0)->id != any.id || arg.type->id != bigint.id)
            throw std::runtime_error("bad table dispatch arguments");
        if (fn.scan) {
            for (size_t i = 1; i < in.arguments->size(); ++i)
                if (bound.arguments.at(i)->id != in.arguments->at(i).type->id)
                    throw std::runtime_error("expected a concrete vararg type");
        }
        // A replacement can have an unqualified name. Closing the
        // original scan must not index a three-part path after dispatch.
        bound.path = {"dispatched_rows"};
        bound.bind = nullptr;
        bound.global = fn.global;
        bound.local = fn.local;
        if (arg.number != 91) bound.scan = fn.scan;
        if (arg.number != 92) bound.in_out = fn.in_out;
        bound.in_out_final = fn.in_out_final;
        return fn.bind(client, in, types, names);
    };
    return family;
}

void rows(Schema &schema) {
    auto fn = std::make_shared<Table>();
    fn->signature.result = &table;
    fn->bind = [](void *, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        auto &arg = in.arguments->at(0);
        Number n = arg.is_null ? 0 : arg.number;
        if (n == -2) {
            names = {std::string(4096, 'a')};
            types = {&bigint};
            return {};
        }
        if (n < 0) throw std::runtime_error("negative row count");
        names = {"i", "remaining"};
        types = {&bigint, &bigint};
        return std::make_unique<TableState>(n);
    };
    fn->global = [](void *, InitInput &in) -> Owner {
        if (in.columns != std::vector<Index>{0, 1} && in.columns != std::vector<Index>{0})
            throw std::runtime_error("missing scan columns");
        ++counts.opened;
        return std::make_unique<TableState>(0);
    };
    fn->local = [](void *, InitInput &in, State *global) -> Owner {
        if (!global || global->n != 0) throw std::runtime_error("missing global state");
        if (in.bind->n == 124) throw std::runtime_error("local init rejected 124");
        return std::make_unique<TableState>(in.bind->n);
    };
    fn->scan = [](void *, ScanInput &in, Chunk &out) {
        ++counts.scans;
        trace();
        auto &next = in.global->n;
        auto step = static_cast<TableState *>(in.bind)->step;
        auto &remaining = in.local->n;
        if (in.bind->n == 125 && next) throw std::runtime_error("scan rejected 125");
        out.count = std::min<Number>(remaining, 17);
        for (Index i = 0; i < out.count; ++i) {
            out.columns.at(0).get<Number>(i) = next++ * step;
            --remaining;
            if (out.columns.size() == 2) out.columns.at(1).get<Number>(i) = remaining;
        }
        for (auto &v : out.columns) v.buffer->set_size(out.count);
    };
    schema.add(25, "upper", std::make_shared<Table>(*fn));
    schema.add(25, "read_blob", std::make_shared<Table>(*fn));
    schema.add(25, "cpp_rows", std::make_shared<Table>(*fn));
    schema.add(25, "cpp_dispatch", dispatcher(fn));

    auto distances = std::make_shared<Table>(*fn);
    distances->signature.parameters.clear();
    distances->bind = [](void *, BindInput &, std::vector<Type> &types, Names &names) -> Owner {
        names = {"i"};
        types = {&distance};
        return std::make_unique<TableState>(2);
    };
    schema.add(25, "cpp_distances", std::move(distances));

    auto echo = std::make_shared<Table>(*fn);
    echo->scan = nullptr;
    echo->bind = [](void *, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        if (in.input_types->size() != 1 || in.input_types->front()->id != bigint.id ||
            *in.input_names != Names{""})
            throw std::runtime_error("bad table input schema");
        names = {"i"};
        types = {&bigint};
        return std::make_unique<TableState>(2);
    };
    echo->in_out = [](void *execution, ScanInput &in, Chunk &args, Chunk &out) -> uint8_t {
        if (!execution || args.count != 1 || args.columns.size() != 1)
            throw std::runtime_error("bad table input batch");
        if (!in.local->n) {
            out.count = 0;
            return 0;
        }
        auto &arg = args.columns[0];
        auto n = arg.valid(0) ? arg.get<Number>(0) : 0;
        if (n == -12) return 3; // BLOCKED
        if (n == -13) return 4; // unknown status
        if (n == -14 && in.global->n) throw std::runtime_error("echo rejected second call");
        ++in.global->n;
        --in.local->n;
        auto &result = out.columns.at(0);
        result.buffer->set_size(1);
        if (arg.valid(0)) result.get<Number>(0) = n;
        else result.buffer->mask().invalidate(0);
        out.count = 1;
        return n == -11 ? 0 : 1;
    };
    schema.add(25, "cpp_echo", std::move(echo));

    auto input = std::make_shared<Table>(*fn);
    input->signature.parameters.push_back({"rows", &table, {}, 0, 0});
    input->scan = nullptr;
    input->bind = [](void *, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        const auto &arg = in.arguments->at(1);
        if (!arg.is_null || arg.type->id != table.id || in.arguments->size() != 2 ||
            *in.input_names != Names{"k", "delta"} || in.input_types->size() != 2 ||
            in.input_types->at(0)->id != bigint.id || in.input_types->at(1)->id != bigint.id)
            throw std::runtime_error("bad relation schema");
        names = {"n"};
        types = {&bigint};
        return std::make_unique<TableState>(in.arguments->at(0).number);
    };
    input->local = [](void *, InitInput &, State *) -> Owner { return std::make_unique<TableState>(0); };
    input->in_out = [](void *, ScanInput &in, Chunk &args, Chunk &out) -> uint8_t {
        if (!args.count || args.count > 2048 || args.columns.size() != 2)
            throw std::runtime_error("bad relation batch");
        // Request a second turn on the same input without emitting rows.
        if (!in.local->n) {
            in.local->n = args.count;
            return 1;
        }
        if (Index(in.local->n) != args.count) throw std::runtime_error("lost relation batch");
        in.local->n = 0;
        in.global->n += args.count;
        auto &result = out.columns.at(0);
        auto &k = args.columns[0];
        auto &delta = args.columns[1];
        out.count = 0;
        for (Index i = 0; i < args.count; ++i) {
            if (k.valid(i) && k.get<Number>(i) < 0) continue;
            if (!k.valid(i) || !delta.valid(i)) result.buffer->mask().invalidate(out.count);
            else result.get<Number>(out.count) = in.bind->n + k.get<Number>(i) + delta.get<Number>(i);
            ++out.count;
        }
        result.buffer->set_size(out.count);
        return 0;
    };
    input->in_out_final = [](void *, ScanInput &in, Chunk &out) -> uint8_t {
        auto &result = out.columns.at(0);
        out.count = 1;
        result.buffer->set_size(1);
        result.get<Number>(0) = in.local->n ? -1 : -in.global->n;
        return in.local->n++ ? 1 : 0;
    };
    schema.add(25, "cpp_dispatch_input", dispatcher(input));
    schema.add(25, "cpp_input", std::move(input));

    auto tally = std::make_shared<Table>(*fn);
    tally->signature.parameters.push_back({"tail", &bigint, {}, 2, 0});
    tally->signature.parameters.push_back({"options", &any, {}, 4, 1});
    tally->bind = [](void *, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        Number step = 0;
        for (const auto &arg : *in.arguments) step += arg.number;
        for (const auto &arg : *in.named) {
            if (arg.second.type->id != bigint.id || arg.second.is_null)
                throw std::runtime_error("expected a BIGINT option");
            step += arg.first == "subtract" ? -arg.second.number : arg.second.number;
        }
        names = {"n"};
        types = {&bigint};
        return std::make_unique<TableState>(2, step);
    };
    auto typed_tally = std::make_shared<Table>(*tally);
    typed_tally->signature.parameters.back().type = &bigint;
    schema.add(25, "cpp_typed_tally", std::move(typed_tally));
    schema.add(25, "cpp_tally", std::move(tally));

    struct Option { std::string name; Names aliases; Type type; };
    using Options = std::vector<Option>;
    auto kwargs = std::make_shared<Table>(*fn);
    kwargs->signature.parameters.push_back({"options", &any, {}, 4, 1});
    kwargs->signature.kwargs = std::make_shared<Options>(Options{{"untyped", {}, &any}, {"stride", {"increment"}, &bigint}});
    kwargs->bind = [](void *, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        auto &count = in.arguments->at(0);
        Number n = count.is_null ? 0 : count.number;
        if (n < 0) throw std::runtime_error("negative row count");
        names = {"i"};
        types = {&bigint};
        if (in.named->empty()) return std::make_unique<TableState>(n, 5);
        if (in.named->size() == 1 && in.named->front().first == "untyped") {
            auto &v = in.named->front().second;
            return std::make_unique<TableState>(n, v.is_null ? -Number(v.type->id) : Number(v.type->id));
        }
        if (in.named->size() != 1 || in.named->front().first != "stride")
            throw std::runtime_error("unexpected option");
        auto &stride = in.named->front().second;
        if (stride.is_null) return std::make_unique<TableState>(0);
        return std::make_unique<TableState>(n, stride.number);
    };
    auto broad = std::make_shared<Table>(*kwargs);
    broad->signature.parameters[0].type = &any;
    broad->signature.kwargs = std::make_shared<Options>(Options{{"untyped", {}, &bigint}, {"stride", {"increment"}, &any}});
    broad->bind = [](void *, BindInput &, std::vector<Type> &, Names &) -> Owner {
        throw std::runtime_error("option type overrode the positional overload");
    };
    schema.add(25, "cpp_option_choice", std::move(broad), std::make_shared<Table>(*kwargs));
    auto wide = std::make_shared<Table>(*kwargs);
    auto options = std::make_shared<Options>();
    for (int i = 0; i < 128; ++i) options->push_back({"opt" + std::to_string(i), {}, &bigint});
    options->push_back({"stride", {"increment", "step"}, &bigint});
    wide->signature.kwargs = options;
    schema.add(25, "cpp_wide_options", std::move(wide));
    schema.add(25, "cpp_options", std::move(kwargs));

    auto value = [](Number n) { return std::make_shared<Value>(Value{&bigint, false, n, {}}); };
    fn->signature.parameters = {{"count", &bigint, value(3), 1, 1}, {"step", &bigint, value(2), 3, 1}};
    fn->bind = [](void *, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        if (in.arguments->size() != 1 || in.named->size() != 1 || in.named->front().first != "step")
            throw std::runtime_error("missing positional or named argument");
        auto &count = in.arguments->front();
        auto &step = in.named->front().second;
        names = {"i"};
        types = {&bigint};
        if (count.is_null || step.is_null) return std::make_unique<TableState>(0);
        if (count.number < 0) throw std::runtime_error("negative row count");
        return std::make_unique<TableState>(count.number, step.number);
    };
    schema.add(25, "cpp_steps", std::make_shared<Table>(*fn));
    fn->signature.parameters[1].type = &any;
    fn->bind = [](void *, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        auto &v = in.named->at(0).second;
        if (in.function->arguments.at(1)->id != any.id)
            throw std::runtime_error("expected a keyword-only ANY parameter");
        names = {"i"};
        types = {&bigint};
        return std::make_unique<TableState>(2, v.is_null ? -Number(v.type->id) : Number(v.type->id));
    };
    schema.add(25, "cpp_any_steps", std::move(fn));
}
} // namespace

extern "C" __attribute__((visibility("default"))) void cppfixture_duckdb_cpp_init(void *loader) {
    Schema schema(loader);
    pragmas(schema);
    scalars(schema);
    aggregate(schema);
    rows(schema);
    schema.check_catalog();
}
