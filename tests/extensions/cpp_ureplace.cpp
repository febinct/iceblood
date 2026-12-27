// Unlinked package exercising both scopes of the 2.0.x replacement scan ABI.
#include "cpp_fixture.cpp"

namespace {
constexpr bool legacy = IB_DUCKDB_PATCH == 0;
struct Input {
    Names path;
    std::string empty;
    const std::string &catalog, &schema, &table;
};

struct Literal {
    virtual ~Literal() = default;
    uint8_t type = 75, kind = 7;
    std::string alias;
    Index location = 0;
    uint8_t tag;
    std::string text;
    Literal(uint8_t tag, std::string text) : tag(tag), text(std::move(text)) {}
};
struct Argument {
    std::string name;
    std::unique_ptr<Literal> expression;
};
static_assert(sizeof(Literal) == 96 && sizeof(Argument) == 40);

// The result owns an expression whose SQL does not include the table alias.
struct Expression {
    virtual ~Expression() = default;
    virtual bool aggregate() const { return false; }
    virtual bool window() const { return false; }
    virtual bool subquery() const { return false; }
    virtual bool scalar() const { return false; }
    virtual bool parameter() const { return false; }
    virtual std::string name() const { return {}; }
    virtual std::string render() const {
        if (!arguments.empty()) throw std::runtime_error("rendered a process-local argument");
        return sql;
    }
    uint8_t type = 140, kind = 9;
    std::string alias;
    Index location = 0;
    Names path;
    std::string empty;
    bool op = false;
    std::vector<Argument> arguments;
    bool distinct = false;
    void *filter = nullptr, *order = nullptr;
    bool export_state = false, legacy_call = false;
    std::string sql;
};
static_assert(sizeof(Expression) == 208);
struct TableRef {
    virtual ~TableRef() { --counts.live; }
    virtual std::string render() const { return expression->render(); }
    uint8_t kind = 5;
    std::string alias = "default_name";
    void *sample = nullptr;
    Index location = 0;
    std::shared_ptr<void> dependency;
    Names columns;
    std::unique_ptr<Expression> expression = std::make_unique<Expression>();
    std::shared_ptr<void> info;
    void *subquery = nullptr;
    uint8_t ordinality = 0;
    explicit TableRef(std::string sql) {
        expression->sql = std::move(sql);
        ++counts.live;
    }
};
static_assert(sizeof(TableRef) == 144 && sizeof(Input) == 80);

struct Payload {
    State first{13}, second{29};
};
const TypeInfo ptr(51, 8);

std::unique_ptr<TableRef> local_call(bool broken = false) {
    auto ref = std::make_unique<TableRef>("");
    auto data = std::make_shared<Payload>();
    ref->info = data;
    auto &expr = *ref->expression;
    expr.path = {"cpp_local"};
    for (auto *state : {&data->first, &data->second}) {
        char text[40];
        std::snprintf(text, sizeof(text), "%p", static_cast<void *>(state));
        expr.arguments.push_back({"", std::make_unique<Literal>(broken ? 5 : 8, text)});
    }
    expr.arguments.push_back({"scale", std::make_unique<Literal>(3, "2")});
    return ref;
}

struct Borrow : State {
    std::weak_ptr<Payload> data;
    const State *first, *second;
    Borrow(const std::shared_ptr<Payload> &payload, const State *a, const State *b, Number n)
        : State(n), data(payload), first(a), second(b) {}
    ~Borrow() override {
        if (data.expired()) ++counts.live;
    }
};
void opaque_tables(Schema &schema) {
    auto fn = std::make_shared<Table>();
    fn->signature.result = &table;
    fn->signature.parameters = {{"first", &ptr, {}, 1}, {"second", &ptr, {}, 1}, {"scale", &bigint, {}, 3}};
    fn->bind = [](void *, BindInput &in, std::vector<Type> &types, Names &names) -> Owner {
        auto &ref = *static_cast<TableRef *>(pointer(&in, 56));
        auto data = std::static_pointer_cast<Payload>(ref.info);
        auto &args = *in.arguments;
        if (!data || args.size() != 2 || in.named->size() != 1 || in.named->at(0).first != "scale" ||
            args[0].type->id != 51 || args[1].type->id != 51 || args[0].is_null || args[1].is_null)
            throw std::runtime_error("missing local arguments");
        auto a = reinterpret_cast<const State *>(args[0].number);
        auto b = reinterpret_cast<const State *>(args[1].number);
        if (a != &data->first || b != &data->second) throw std::runtime_error("wrong local arguments");
        types = {&bigint};
        names = {"n"};
        return std::make_unique<Borrow>(data, a, b, in.named->at(0).second.number);
    };
    fn->scan = [](void *, ScanInput &in, Chunk &out) {
        auto &bind = static_cast<Borrow &>(*in.bind);
        if (bind.data.expired()) throw std::runtime_error("expired local argument");
        out.count = bind.n > 0;
        if (out.count) out.columns.at(0).get<Number>(0) = (bind.first->n + bind.second->n) * bind.n--;
        out.columns.at(0).buffer->set_size(out.count);
    };
    schema.add(25, "cpp_local", std::move(fn));
    auto wrap = std::make_shared<Table>();
    wrap->signature.result = &table;
    wrap->signature.parameters.clear();
    wrap->replace = [](void *, BindInput &) { return local_call(); };
    schema.add(25, "cpp_local_wrapper", std::move(wrap));
}

std::unique_ptr<TableRef> replace(void *client, Input &in, State *data) {
    if (!client || !data || in.path.empty() || &in.table != &in.path.back() ||
        &in.schema != (in.path.size() > 1 ? &in.path[in.path.size() - 2] : &in.empty) ||
        &in.catalog != (in.path.size() > 2 ? &in.path.front() : &in.empty))
        throw std::runtime_error("bad replacement scan input");
    if (in.table == "client_scan") {
        if (data->n != 0) throw std::runtime_error("missed client scan");
        return std::make_unique<TableRef>("cpp_options(2, stride := 3)");
    }
    if (data->n == 0) return {};
    if (in.table == "first_scan")
        return std::make_unique<TableRef>("cpp_options(2, stride := " + std::to_string(data->n) + ")");
    if (data->n == 1) return {};
    if (in.path == Names{"Catalog", "Schema", "entry"})
        return std::make_unique<TableRef>("cpp_options(2, stride := 7)");
    if (in.path == Names{"Catalog.Schema.entry"})
        return std::make_unique<TableRef>("cpp_options(2, stride := 9)");
    if (in.table == "rejected_scan") throw std::runtime_error("C++ scan rejected name");
    if (in.table == "unsafe_scan") return std::make_unique<TableRef>("cpp_rows(1); select 2");
    if (in.table == "computed_scan") return std::make_unique<TableRef>("cpp_rows((select 2))");
    if (in.table == "internal_scan") return std::make_unique<TableRef>("range(1)");
    if (in.table == "oversized_scan") return std::make_unique<TableRef>(std::string(1 << 20, 'a'));
    if (in.table == "opaque_scan") return local_call();
    if (in.table == "opaque_text") return local_call(true);
    if (in.table == "opaque_malformed") {
        auto ref = local_call();
        ref->expression->arguments[0].expression->text = "0xgh";
        return ref;
    }
    if (in.table == "opaque_info") {
        auto ref = std::make_unique<TableRef>("");
        ref->info = std::make_shared<State>(9);
        ref->expression->path = {"cpp_rows"};
        ref->expression->arguments.push_back({"", std::make_unique<Literal>(3, "1")});
        return ref;
    }
    return {};
}

struct Registration {
    decltype(&replace) callback = replace;
    Owner data;
    explicit Registration(Number n) : data(std::make_unique<State>(n)) {}
};
using Scans = std::vector<std::shared_ptr<void>>;
}

namespace duckdb {
struct DBConfig {
    char lock[48];
    Scans scans;
};
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
struct ExtensionCallback {
    static void Register(DBConfig &, shared_ptr<ExtensionCallback>);
    virtual ~ExtensionCallback() = default;
    virtual void open(void *client) {
        auto *bytes = static_cast<char *>(client);
        auto &local = *reinterpret_cast<Scans *>(bytes + (legacy ? 256 : 280));
        local.push_back(std::make_shared<Registration>(0));
    }
    virtual void close(void *) {}
    virtual void loading(void *, const std::string &) {}
    virtual void loaded(void *, const std::string &) {}
    virtual void failed(void *, const std::string &, const void *) {}
};
}

extern "C" __attribute__((visibility("default"))) void cppureplace_duckdb_cpp_init(void *loader) {
    Schema schema(loader, legacy);
    rows(schema);
    opaque_tables(schema);
    auto *db = static_cast<char *>(pointer(loader, 0));
    auto &config = *reinterpret_cast<duckdb::DBConfig *>(db + 16);
    config.scans.push_back(std::make_shared<Registration>(1));
    config.scans.push_back(std::make_shared<Registration>(2));
    duckdb::ExtensionCallback::Register(config, {std::make_shared<duckdb::ExtensionCallback>()});
}
