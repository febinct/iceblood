// Import query APIs from the worker, as an unlinked C++ package would.
// Optional conformance runs use the declarations of each matching release.
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#ifdef IB_DUCKDB_HEADERS
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/parser/sql_statement.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/transaction/transaction.hpp"
static_assert(sizeof(duckdb::Connection) == 24);
static_assert(sizeof(duckdb::BaseQueryResult) == 336);
static_assert(sizeof(duckdb::PreparedStatement) == 528);
#else
namespace duckdb {
struct DatabaseInstance;
struct AttachedDatabase;
struct ClientContext;
struct DuckDB {
    std::shared_ptr<DatabaseInstance> instance;
    explicit DuckDB(DatabaseInstance &);
    ~DuckDB();
    bool ExtensionIsLoaded(const std::string &);
    uint64_t NumberOfThreads();
    static uint64_t StandardVectorSize();
};
struct Transaction {
    static Transaction &Get(ClientContext &, AttachedDatabase &);
};
struct ExtensionLoader { DatabaseInstance &GetDatabaseInstance() const; };
struct Value {
    void *type;
    bool null;
    char tail[39];
    Value(Value &&) noexcept;
    Value(const Value &);
    Value(std::nullptr_t);
    Value(std::string);
    static Value BIGINT(int64_t);
    ~Value();
    bool IsNull() const { return null; }
    std::string ToString() const;
    template<class T> T GetValue() const;
};
struct DataChunk {
    char vectors[24];
    std::optional<uint64_t> count;
    char cache[24];
    ~DataChunk();
    void Flatten();
    uint64_t size() const { return count.value(); }
    Value GetValue(uint64_t, uint64_t) const;
};
struct Identifier {
    std::string name;
    const std::string &GetIdentifierName() const { return name; }
};
struct SettingLookupResult {
    uint8_t scope;
    operator bool() const { return scope != 3; }
};
struct DatabaseInstance {
    SettingLookupResult TryGetCurrentSetting(const Identifier &, Value &) const;
};
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
template<class T, class D = std::default_delete<T>, bool = true>
struct unique_ptr : std::unique_ptr<T, D> { using std::unique_ptr<T, D>::unique_ptr; };
enum class StatementType : uint8_t { SELECT_STATEMENT = 1, INSERT_STATEMENT = 2 };
struct SQLStatement {
    explicit SQLStatement(StatementType type) : type(type) {}
    virtual ~SQLStatement() = default;
    virtual std::string ToString() const = 0;
    virtual unique_ptr<SQLStatement> Copy() const = 0;
    StatementType type;
    uint32_t offset = 0, length = 0;
    std::unordered_map<std::string, uint64_t> parameters;
    bool anonymous = false;
    std::string query;
};
struct ResultFormat;
struct ColumnDataRow {
    DataChunk &chunk;
    uint64_t row, base;
    uint64_t RowIndex() const;
    Value GetValue(uint64_t) const;
};
struct BufferHandle {
    std::shared_ptr<void> handle;
    void *node;
    ~BufferHandle();
};
struct ColumnDataRowCollection {
    std::vector<ColumnDataRow> rows;
    std::vector<std::unique_ptr<DataChunk>> chunks;
    std::shared_ptr<void> database;
    std::unordered_map<uint64_t, BufferHandle> handles;
    char state[48];
    std::vector<uint64_t> ids;
    size_t size() const { return rows.size(); }
    Value GetValue(uint64_t, uint64_t) const;
    const ColumnDataRow &operator[](uint64_t i) const;
};
struct ColumnDataCollection {
    char allocator[16];
    std::vector<void *> types;
    uint64_t count;
    char state[72];
    ~ColumnDataCollection();
    uint64_t Count() const { return count; }
    uint64_t ColumnCount() const { return types.size(); }
    ColumnDataRowCollection GetRows() const;
    Value GetValue(uint64_t, uint64_t) const;
};
struct ChunkRetainedCollection {
    virtual ~ChunkRetainedCollection();
    ColumnDataCollection &Get();
    std::unique_ptr<ColumnDataCollection> Take();
};
struct BaseQueryResult {
    char metadata[328];
    virtual ~BaseQueryResult();
    bool HasError() const;
    const std::string &GetError() const;
    uint64_t ColumnCount() const;
};
enum class QueryResultState : uint8_t { FINISHED = 4, EXECUTION_ERROR = 5 };
struct QueryResult : BaseQueryResult {
    char state[120];
    std::unique_ptr<ChunkRetainedCollection> collection;
    ~QueryResult() override;
    void PrepareCollected(const char *);
    ColumnDataCollection &Collection() {
        PrepareCollected("chunk");
        return collection->Get();
    }
    std::unique_ptr<ColumnDataCollection> TakeCollection() {
        PrepareCollected("chunk");
        auto data = collection->Take();
        collection.reset();
        return data;
    }
    QueryResultState Poll();
    QueryResultState ExecuteTask();
    bool IsOpen();
    const Identifier &ColumnName(uint64_t) const;
    uint64_t RowCount();
    std::unique_ptr<DataChunk> FetchRaw();
    std::unique_ptr<DataChunk> Fetch() {
        auto chunk = FetchRaw();
        if (chunk) chunk->Flatten();
        return chunk;
    }
};
template<class T, bool safe = true, class Allocator = std::allocator<T>>
struct vector : std::vector<T, Allocator> {};
struct QueryParameters {
    void *args = nullptr;
    std::shared_ptr<void> format;
};
struct StatementParameter {
    Identifier identifier;
    uint64_t index;
    void *type;
};
struct StatementSignature {
    std::vector<Identifier> names;
    std::vector<void *> types;
    std::vector<StatementParameter> parameters;
    char properties[136];
    bool metadata_deferred;
    ~StatementSignature();
};
struct ClientContext {
    void RunFunctionInTransaction(const std::function<void()> &, bool = true);
    StatementSignature BindStatement(unique_ptr<SQLStatement>);
    unique_ptr<QueryResult> RunInternalStatement(unique_ptr<SQLStatement>, const QueryParameters &);
    unique_ptr<QueryResult> SubmitInternalStatement(unique_ptr<SQLStatement>, const QueryParameters &);
};
struct PreparedStatement {
    alignas(8) char storage[528];
    ~PreparedStatement();
    bool HasError() const;
    const std::string &GetError();
    const std::string &GetQuery() const;
    bool MetadataAvailable() const;
    uint64_t ColumnCount() const;
    uint64_t GetParameterCount() const;
    std::unique_ptr<QueryResult> Execute(vector<Value> &, const QueryParameters & = {});
    std::unique_ptr<QueryResult> Submit(vector<Value> &, const QueryParameters & = {});
};
struct Connection {
    std::shared_ptr<ClientContext> context;
    uint64_t id;
    explicit Connection(DatabaseInstance &);
    explicit Connection(DuckDB &);
    std::unique_ptr<QueryResult> Query(unique_ptr<SQLStatement>, shared_ptr<ResultFormat> = {});
    std::unique_ptr<QueryResult> Submit(unique_ptr<SQLStatement>, vector<Value> &, const QueryParameters & = {});
    std::unique_ptr<PreparedStatement> Prepare(unique_ptr<SQLStatement>);
    Connection(Connection &&) noexcept;
    Connection &operator=(Connection &&) noexcept;
    ~Connection();
    bool IsAutoCommit();
    bool HasActiveTransaction();
    std::unique_ptr<QueryResult> Query(const std::string &);
    std::unique_ptr<QueryResult> Submit(const std::string &, vector<Value> &, const QueryParameters & = {});
    std::unique_ptr<PreparedStatement> Prepare(const std::string &);
#if IB_DUCKDB_PATCH
    vector<unique_ptr<SQLStatement>> ExtractStatements(const std::string &, bool = true);
#else
    vector<unique_ptr<SQLStatement>> ExtractStatements(const std::string &);
#endif
};
}
#endif

static_assert(sizeof(duckdb::SQLStatement) == 120);
static_assert(sizeof(duckdb::StatementParameter) == 48 && sizeof(duckdb::StatementSignature) == 216);
static_assert(sizeof(duckdb::ColumnDataCollection) == 120);
static_assert(sizeof(duckdb::ColumnDataRowCollection) == 192);
static_assert(sizeof(duckdb::ColumnDataRow) == 24);
static_assert(sizeof(duckdb::QueryResult) == 464);

namespace {
constexpr bool legacy = IB_DUCKDB_PATCH == 0;
template<class T> T &at(void *p, size_t offset = 0) {
    return *reinterpret_cast<T *>(static_cast<unsigned char *>(p) + offset);
}

struct Transaction { uint64_t fields[5]; };
struct Name { uint8_t kind; std::vector<std::string> path; };
void *main_schema(void *db) {
    auto *catalog = at<void *>(db, 392);
    using Find = void *(*)(void *, Transaction, const Name &, uint8_t);
    return at<Find>(at<void *>(catalog), 9 * 8)(catalog, {}, {2, {"main"}}, 0);
}

void *check_items(void *client) {
    auto *data = at<void *>(client, legacy ? 552 : 576);
    auto *schema = main_schema(at<void *>(data, 16));
    using Get = void *(*)(void *, Transaction, const Name &);
    auto *table = at<Get>(at<void *>(schema), (legacy ? 31 : 32) * 8)(schema, {}, {1, {"items"}});
    if (!table || !at<bool>(table, 65)) throw std::runtime_error("missing temp.items");
    using Index = uint64_t (*)(void *, std::string &, bool);
    auto index = at<Index>(at<void *>(table), 25 * 8);
    std::string id = "ID", label = "label";
    if (index(table, id, false) != 0 || index(table, label, false) != 1)
        throw std::runtime_error("wrong temp.items columns");
    return table;
}

// A parsed CREATE MACRO can reach the catalog directly, without calling
// Connection::Query. Its definition is borrowed only for CreateFunction.
struct ParsedMacro {
    uint8_t type = 2;
    std::vector<void *> parameters;
    std::vector<std::pair<std::string, void *>> defaults;
    std::unordered_map<std::string, size_t> indexes;
    std::vector<void *> types;
    const std::string *body = nullptr;

    virtual ~ParsedMacro() = default;
    virtual std::unique_ptr<ParsedMacro> copy() const { return std::make_unique<ParsedMacro>(*this); }
    virtual std::string sql() const { return *body; }
};
struct CreateMacro {
    char prefix[9]{};
    uint8_t kind = 30, conflict = 2;
    bool temporary = false, internal = false;
    char reserved[251]{};
    std::vector<std::string> path{"", "main", "loaded_macro"};
    std::string empty, alias;
    std::vector<void *> descriptions;
    std::vector<ParsedMacro *> forms;
};
static_assert(offsetof(CreateMacro, forms) == 376);

int64_t install_macro(void *state, const std::string &sql, uint8_t conflict) {
    auto *client = at<void *>(at<void *>(at<void *>(state, 16), 8), 32);
    auto *meta = at<void *>(client, legacy ? 576 : 600);
    auto *data = at<void *>(client, legacy ? 552 : 576);
    const auto &name = at<std::string>(data, 104);
    void *db = nullptr;
    for (auto *opened : at<std::vector<void *>>(meta, 232))
        if (at<std::string>(opened, 32) == name) db = opened;
    if (!db) throw std::runtime_error("missing current database");
    auto *catalog = at<void *>(db, 392);
    using Find = void *(*)(void *, Transaction, const Name &, uint8_t);
    auto find = at<Find>(at<void *>(catalog), 9 * 8);
    auto *schema = find(catalog, {}, {2, {name, "", "main"}}, 0);
    if (find(catalog, {}, {2, {name, "other", "main"}}, 1) ||
        find(catalog, {}, {2, {"missing", "", "main"}}, 1))
        throw std::runtime_error("unexpected schema match");
    using Version = std::optional<uint64_t> (*)(void *, void *);
    at<Version>(at<void *>(catalog), 6 * 8)(catalog, client);
    if (at<int>(db, 408) == 1 || at<bool>(meta, 264)) throw std::runtime_error("catalog is read-only");
    auto *tx = &duckdb::Transaction::Get(at<duckdb::ClientContext>(client), at<duckdb::AttachedDatabase>(db));
    at<void (*)(void *)>(at<void *>(tx), 2 * 8)(tx);
    auto mark = at<void (*)(void *, uint64_t)>(at<void *>(tx), 3 * 8);
    bool blocked = false;
    try { mark(tx, 1); } // INSERT_DATA
    catch (const std::runtime_error &) { blocked = true; }
    if (!blocked) throw std::runtime_error("unexpected permission to insert data");
    mark(tx, 16); // CREATE_CATALOG_ENTRY
    ParsedMacro macro;
    macro.body = &sql;
    CreateMacro info;
    info.path[0] = name;
    info.conflict = conflict;
    info.forms = {&macro};
    Transaction transaction{};
    transaction.fields[2] = reinterpret_cast<uint64_t>(tx);
    using Add = void *(*)(void *, Transaction, CreateMacro &);
    at<Add>(at<void *>(schema), (legacy ? 21 : 22) * 8)(schema, transaction, info);
    return 1;
}

// Like a rewritten statement, the tree renders differently from the source
// script retained for diagnostics. Rendering and destruction run in the package.
struct Rewritten : duckdb::SQLStatement {
    std::string sql;
    explicit Rewritten(const std::string &text, duckdb::StatementType kind = duckdb::StatementType::SELECT_STATEMENT)
        : SQLStatement(kind), sql(text) {
        query = "select -1::bigint; select -2::bigint";
    }
    std::string ToString() const override { return sql; }
    duckdb::unique_ptr<duckdb::SQLStatement> Copy() const override {
        return duckdb::unique_ptr<duckdb::SQLStatement>(new Rewritten(sql, type));
    }
};

int64_t bind_signature(duckdb::DatabaseInstance &db, const std::string &sql) {
    using namespace duckdb;
    // The first connection disappears before either statement is bound.
    auto trees = Connection(db).ExtractStatements(sql);
    if (trees.size() != 2) throw std::runtime_error("expected two SELECT trees");
    auto direct = trees[0]->Copy();
    auto parameterized = trees[1]->Copy();
    trees.clear();
    Connection connection(db);
    auto &client = *connection.context;
    auto check = [](const StatementSignature &s) {
        if (s.metadata_deferred != !s.parameters.empty() || s.names.size() != 1 || s.types.size() != 1 ||
            s.names[0].GetIdentifierName() != "id")
            throw std::runtime_error("bad bound result schema");
#ifdef IB_DUCKDB_HEADERS
        if (s.types[0].id() != LogicalTypeId::BIGINT || !s.properties.IsReadOnly())
            throw std::runtime_error("bad bound type or write flag");
#endif
    };
    auto result = client.RunInternalStatement(direct->Copy(), {});
    if (result->HasError()) throw std::runtime_error(result->GetError());
    auto schema = client.BindStatement(std::move(direct));
    check(schema);
    if (!schema.parameters.empty()) throw std::runtime_error("unexpected bound parameter");
    auto signature = client.BindStatement(parameterized->Copy());
    check(signature);
    if (signature.parameters.size() != 1 || signature.parameters[0].index != 1 ||
        signature.parameters[0].identifier.GetIdentifierName() != "1")
        throw std::runtime_error("bad bound input schema");
    if (connection.HasActiveTransaction()) throw std::runtime_error("bind left an open transaction");
    auto id = result->Fetch()->GetValue(0, 0).GetValue<int64_t>();
    vector<Value> args;
    args.push_back(Value::BIGINT(id));
    auto submitted = connection.Submit(std::move(parameterized), args);
    if (submitted->HasError()) throw std::runtime_error(submitted->GetError());
    return submitted->Fetch()->GetValue(0, 0).GetValue<int64_t>();
}

int64_t bind_insert(duckdb::DatabaseInstance &db, const std::string &sql) {
    using namespace duckdb;
    Connection connection(db);
    auto &client = *connection.context;
    duckdb::unique_ptr<SQLStatement> write(new Rewritten(sql, StatementType::INSERT_STATEMENT));
    auto signature = client.BindStatement(std::move(write));
#ifdef IB_DUCKDB_HEADERS
    if (signature.properties.IsReadOnly()) throw std::runtime_error("bound write reported as read-only");
#endif
    if (signature.names.size() != 1 || signature.names[0].GetIdentifierName() != "id")
        throw std::runtime_error("wrong RETURNING schema");
    auto rows = connection.ExtractStatements("select count(*)::bigint as n from bound_items");
    auto result = client.SubmitInternalStatement(std::move(rows[0]), {});
    if (result->HasError()) throw std::runtime_error(result->GetError());
    return result->Fetch()->GetValue(0, 0).GetValue<int64_t>();
}

int64_t parsed(duckdb::DatabaseInstance &db, const std::string &sql) {
    using namespace duckdb;
    auto connection = [&] {
        DuckDB handle(db);
        if (handle.instance.get() != &db || !handle.ExtensionIsLoaded("cppquery") ||
            handle.NumberOfThreads() != 1 || DuckDB::StandardVectorSize() != 2048)
            throw std::runtime_error("incorrect worker database handle");
        Value setting(nullptr);
        if (!db.TryGetCurrentSetting(Identifier{"autoload_known_extensions"}, setting) ||
            setting.GetValue<bool>() || db.TryGetCurrentSetting(Identifier{"missing_worker_setting"}, setting))
            throw std::runtime_error("incorrect database setting scope");
        return Connection(handle);
    }();

    bool ran = false;
    connection.context->RunFunctionInTransaction([&] { ran = connection.HasActiveTransaction(); });
    if (!ran || connection.HasActiveTransaction()) throw std::runtime_error("catalog callback lost transaction");
    try {
        connection.context->RunFunctionInTransaction([] { throw std::runtime_error("catalog failure"); });
        throw std::runtime_error("catalog exception swallowed");
    } catch (const std::runtime_error &e) {
        if (std::string(e.what()) != "catalog failure" || connection.HasActiveTransaction()) throw;
    }

    auto value = [](auto result) {
        if (result->HasError()) throw std::runtime_error(result->GetError());
        if (result->RowCount() != 1 || result->ColumnCount() != 1)
            throw std::runtime_error("expected one scalar result");
        return result->Fetch()->GetValue(0, 0).template GetValue<int64_t>();
    };
    auto statement = [](const std::string &text) {
        return duckdb::unique_ptr<SQLStatement>(new Rewritten(text));
    };
    auto direct = value(connection.Query(statement(sql)));
    auto bound = connection.Prepare(statement("select ?::bigint as n"));
    if (bound->HasError()) throw std::runtime_error(bound->GetError());
    vector<Value> args;
    args.push_back(Value::BIGINT(direct));
    if (value(bound->Execute(args)) != direct ||
        value(connection.Submit(statement("select ?::bigint as n"), args)) != direct)
        throw std::runtime_error("parsed statement lost bound parameter");
    auto invalid = connection.Prepare(duckdb::unique_ptr<SQLStatement>{});
    if (!invalid->HasError() || invalid->GetError().find("missing nested SQL statement") == std::string::npos)
        throw std::runtime_error("null SQL statement accepted");
    return direct;
}

int64_t prepared(duckdb::DatabaseInstance &db, const std::string &sql) {
    using namespace duckdb;
    vector<Value> values;
    int64_t sum = 0;
    auto stmt = [&] {
        Connection first(db);
        auto statement = first.Prepare(sql);
        if (statement->HasError()) throw std::runtime_error(statement->GetError());
        if (statement->MetadataAvailable() || statement->GetQuery() != sql ||
            statement->GetParameterCount() != 2 || statement->ColumnCount() != 2)
            throw std::runtime_error("bad prepared statement metadata");
#ifdef IB_DUCKDB_HEADERS
        if (statement->GetStatementProperties().IsReadOnly() != (sql.find("select") == 0))
            throw std::runtime_error("bad prepared modification metadata");
#endif
        auto known = first.Prepare("select 42::bigint as id");
        if (known->HasError() || !known->MetadataAvailable() || known->ColumnCount() != 1 ||
            known->GetParameterCount() != 0)
            throw std::runtime_error("bad unparameterized statement metadata");
        Connection moved(std::move(first));
        Connection connection(db);
        connection = std::move(moved);
        if (!connection.IsAutoCommit() || connection.HasActiveTransaction())
            throw std::runtime_error("prepared transaction still active");
        auto missing = statement->Execute(values);
        if (!missing->HasError() || missing->Poll() != QueryResultState::EXECUTION_ERROR)
            throw std::runtime_error("missing parameters accepted");
        std::string label("quoted '?;\0tail", 15);
        auto verify = [&](auto result, int64_t number, bool null) {
            if (result->HasError()) throw std::runtime_error(result->GetError());
            if (result->Poll() != QueryResultState::FINISHED || result->IsOpen() ||
                result->ExecuteTask() != QueryResultState::FINISHED || result->RowCount() != 1)
                throw std::runtime_error("bad prepared result state");
            auto chunk = result->Fetch();
            auto text = chunk->GetValue(1, 0);
            auto id = chunk->GetValue(0, 0).template GetValue<int64_t>();
            if (id != number || text.IsNull() != null ||
                (!null && text.template GetValue<std::string>() != label))
                throw std::runtime_error("bad bound value");
            return id;
        };
        values.push_back(Value::BIGINT(-31));
        values.emplace_back(label);
        sum += verify(statement->Execute(values), -31, false);
        values.clear();
        values.push_back(Value::BIGINT(99));
        values.emplace_back(nullptr);
        sum += verify(statement->Submit(values), 99, true);
        verify(connection.Submit("select ?::bigint as id, ?::varchar as label", values), 99, true);
#ifdef IB_DUCKDB_HEADERS
        if (!connection.context->GetConnectionId()) throw std::runtime_error("missing connection id");
        verify(connection.Query("select ?::bigint as id, ?::varchar as label", int64_t(-31), label), -31, false);
#endif
        return statement;
    }();
    auto closed = stmt->Execute(values);
    if (!closed->HasError() || closed->GetError().find("closed") == std::string::npos)
        throw std::runtime_error("prepared statement kept its connection open");
    return sum;
}

int64_t execute(duckdb::DatabaseInstance &db, const std::string &sql) {
    auto result = [&] {
        duckdb::Connection connection(db);
        if (sql == "select id, label from items") check_items(connection.context.get());
        if (sql == "select id, label from items order by id") {
            auto *old = check_items(connection.context.get());
            auto read = connection.Query("select 1");
            if (read->HasError() || check_items(connection.context.get()) != old)
                throw std::runtime_error("catalog changed on read");
            auto changed = connection.Query("alter table items add column added integer");
            if (changed->HasError()) throw std::runtime_error(changed->GetError());
            auto *fresh = check_items(connection.context.get());
            using Index = uint64_t (*)(void *, std::string &, bool);
            auto index = at<Index>(at<void *>(fresh), 25 * 8);
            std::string added = "added";
            if (old == fresh || index(fresh, added, false) != 2 || index(old, added, true) != UINT64_MAX)
                throw std::runtime_error("stale or overwritten catalog entry after nested ALTER");
        }
        return connection.Query(sql);
    }();
    // Results and fetched chunks must survive their respective owners.
    if (result->HasError()) {
        if (result->RowCount() || result->ColumnCount()) throw std::runtime_error("bad failed result");
        throw std::runtime_error(result->GetError());
    }
    if (result->ColumnCount() != 2 || result->ColumnName(0).GetIdentifierName() != "id" ||
        result->ColumnName(1).GetIdentifierName() != "label")
        throw std::runtime_error("bad nested SQL result schema");
    uint64_t rows = result->RowCount();
    int64_t total = 0;
    auto chunk = result->Fetch();
    while (chunk) {
        auto next = result->Fetch();
        if (!next) result.reset();
        auto n = chunk->size();
        if (!n || n > rows || n > 2048) throw std::runtime_error("bad nested SQL chunk size");
        for (uint64_t i = 0; i < n; ++i) {
            auto id = chunk->GetValue(0, i);
            auto label = chunk->GetValue(1, i);
            if (id.IsNull() != label.IsNull()) throw std::runtime_error("bad nested SQL NULLs");
            if (id.IsNull()) continue;
            if (label.GetValue<std::string>() != "x") throw std::runtime_error("bad nested SQL string");
            total += id.GetValue<int64_t>();
        }
        rows -= n;
        chunk = std::move(next);
    }
    if (rows) throw std::runtime_error("bad nested SQL row count");
    return total;
}

int64_t collect(duckdb::DatabaseInstance &db, const std::string &sql) {
    // Exercise the inline Collection and TakeCollection accessors, including
    // consumption by a package after the client and result have gone away.
    auto result = duckdb::Connection(db).Query(sql);
    if (result->HasError()) {
        result->Collection();
        throw std::runtime_error("collected an unsuccessful query");
    }
    auto count = result->RowCount();
    auto first = result->Fetch();
    auto &data = result->Collection();
    if (data.ColumnCount() != 2 || data.Count() != count || bool(first) != (count != 0))
        throw std::runtime_error("bad collected schema");
    auto materialized = data.GetRows();
    const auto rows = std::move(materialized);
    if (rows.size() != count) throw std::runtime_error("bad collected row count");
    auto second = result->Fetch();
    if (bool(second) != (count > 2048) ||
        (second && second->GetValue(0, 0).ToString() != data.GetValue(0, 2048).ToString()))
        throw std::runtime_error("collection changed the fetch cursor");
    auto taken = result->TakeCollection();
    bool rejected = false;
    try {
        result->Collection();
    } catch (const std::exception &) {
        rejected = true;
    }
    if (!rejected) throw std::runtime_error("collected a consumed result");
    result.reset();
    first.reset();
    second.reset();
    if (count && taken->GetValue(0, count - 1).ToString() != rows.GetValue(0, count - 1).ToString())
        throw std::runtime_error("lost taken result");
    taken.reset();
    int64_t sum = 0;
    for (uint64_t i = count; i > 0; --i) {
        auto n = i - 1;
        auto value = rows.GetValue(0, n);
        if (rows[n].RowIndex() != n || value.ToString() != rows[n].GetValue(1).ToString())
            throw std::runtime_error("bad random access to collected row");
        if (!value.IsNull()) sum += value.GetValue<int64_t>();
    }
    return sum;
}

// Minimal producer of a volatile scalar registration on both releases.
struct Type {
    void *vptr = nullptr;
    uint8_t kind = 0, id, physical, immortal = 1;
    uint32_t refs = 0;
    std::string alias;
    void *extension = nullptr;
    Type(uint8_t id, uint8_t physical) : id(id), physical(physical) {}
};
const Type bigint(14, 9), varchar(25, 200);
struct Parameter {
    std::string name = "sql";
    const Type *type = &varchar;
    std::shared_ptr<void> fallback;
    uint8_t kind = 0, named = 0;
};
struct Text {
    uint32_t size;
    char payload[12];
    std::string get() const {
        const char *p = payload;
        if (size > 12) std::memcpy(&p, payload + 4, sizeof(p));
        return {p, size};
    }
};
struct Buffer {
    // Read the worker's virtual slot explicitly. This local view has no
    // derived class, so an optimizer can otherwise emit a pure virtual call.
    void **vptr;
    void *data() { return reinterpret_cast<void *(*)(void *)>(vptr[2])(this); }
    std::weak_ptr<void> self;
    uint8_t encoding;
};
struct Vector { const Type *type; std::shared_ptr<Buffer> buffer; };
struct ExpressionState;
struct Input { std::vector<Vector> columns; uint64_t count; };
struct Scalar {
    void *vptr = nullptr;
    std::string name = "cpp_query", extra;
    std::vector<std::string> qualified{name};
    char reserved[32]{};
    std::vector<Parameter> parameters{Parameter{}};
    std::shared_ptr<void> kwargs;
    const Type *result = &bigint;
    uint8_t stability = 1;
    uint8_t properties[7]{};
    std::function<void(Input &, ExpressionState &, Vector &)> call;
    char callbacks[120]{};
    std::shared_ptr<void> info;
    std::vector<uint8_t> argument_properties;
};
struct Create {
    char prefix[9]{};
    uint8_t kind = 26;
    char reserved[254]{};
    std::vector<std::string> path{"main", "cpp_query"};
    char padding[88]{};
    std::string name = "cpp_query";
    std::vector<std::shared_ptr<const void>> functions;
};
static_assert(sizeof(Create) == 432 && sizeof(Scalar) == 376);
}

extern "C" __attribute__((visibility("default")))
void cppquery_duckdb_cpp_init(duckdb::ExtensionLoader &loader) {
    auto &db = loader.GetDatabaseInstance();
    if (execute(db, "select 42::bigint as id, 'x'::varchar as label") != 42)
        throw std::runtime_error("failed nested SQL during registration");
    auto manager = at<void *>(&db, legacy ? 1656 : 1712);
    auto schema = main_schema(at<void *>(manager, 8));
    using Register = void *(*)(void *, Transaction, Create &);
    auto publish = [&](const std::string &name, auto run) {
        auto function = std::make_shared<Scalar>();
        function->name = name;
        function->qualified = {name};
        function->call = [&db, run](Input &in, ExpressionState &state, Vector &out) {
            auto &buffer = *in.columns.at(0).buffer;
            auto input = static_cast<Text *>(buffer.data());
            auto output = static_cast<int64_t *>(out.buffer->data());
            for (uint64_t i = 0; i < in.count; ++i) {
                auto sql = input[buffer.encoding == 2 ? 0 : i].get();
                if constexpr (std::is_invocable_v<decltype(run), void *, const std::string &>)
                    output[i] = run(&state, sql);
                else output[i] = run(db, sql);
            }
        };
        Create create;
        create.name = name;
        create.path = {"main", name};
        create.functions.push_back(function);
        at<Register>(at<void *>(schema), (legacy ? 21 : 22) * 8)(schema, {}, create);
    };
    publish("cpp_query", execute);
    publish("cpp_macro", [](void *state, const std::string &sql) { return install_macro(state, sql, 2); });
    publish("cpp_macro_if_absent", [](void *state, const std::string &sql) { return install_macro(state, sql, 1); });
    publish("cpp_prepared", prepared);
    publish("cpp_bind_signature", bind_signature);
    publish("cpp_bind_insert", bind_insert);
    duckdb::Connection registration(db);
    registration.context->RunFunctionInTransaction([&] { publish("cpp_parsed", parsed); });
    publish("cpp_collect", collect);
}
