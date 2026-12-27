// Unlinked package exercising both scopes of the 2.0.x replacement scan ABI.
#include "cpp_fixture.cpp"

namespace {
constexpr bool legacy = IB_DUCKDB_PATCH == 0;
struct Input {
    Names path;
    std::string empty;
    const std::string &catalog, &schema, &table;
};

// The result owns an expression whose SQL does not include the table alias.
struct Expression {
    virtual ~Expression() = default;
    virtual bool aggregate() const { return false; }
    virtual bool window() const { return false; }
    virtual bool subquery() const { return false; }
    virtual bool scalar() const { return false; }
    virtual bool parameter() const { return false; }
    virtual std::string name() const { return {}; }
    virtual std::string render() const { return sql; }
    uint8_t type = 140, kind = 9;
    std::string sql;
};
struct TableRef {
    virtual ~TableRef() { --counts.live; }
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
    if (in.table == "opaque_scan") {
        auto ref = std::make_unique<TableRef>("cpp_rows(1)");
        ref->info = std::make_shared<State>(9);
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
    auto *db = static_cast<char *>(pointer(loader, 0));
    auto &config = *reinterpret_cast<duckdb::DBConfig *>(db + 16);
    config.scans.push_back(std::make_shared<Registration>(1));
    config.scans.push_back(std::make_shared<Registration>(2));
    duckdb::ExtensionCallback::Register(config, {std::make_shared<duckdb::ExtensionCallback>()});
}
