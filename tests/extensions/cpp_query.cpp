// Import query APIs from the worker, as an unlinked C++ package would.
// Optional conformance runs use the declarations of each matching release.
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef IB_DUCKDB_HEADERS
#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
static_assert(sizeof(duckdb::Connection) == 24);
static_assert(sizeof(duckdb::BaseQueryResult) == 336);
static_assert(sizeof(duckdb::QueryResult) == 464);
static_assert(sizeof(duckdb::PreparedStatement) == 528);
#else
namespace duckdb {
struct DatabaseInstance;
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
struct BaseQueryResult {
    virtual ~BaseQueryResult();
    bool HasError() const;
    const std::string &GetError() const;
    uint64_t ColumnCount() const;
};
enum class QueryResultState : uint8_t { FINISHED = 4, EXECUTION_ERROR = 5 };
struct QueryResult : BaseQueryResult {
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
    std::shared_ptr<void> context;
    uint64_t id;
    explicit Connection(DatabaseInstance &);
    Connection(Connection &&) noexcept;
    Connection &operator=(Connection &&) noexcept;
    ~Connection();
    bool IsAutoCommit();
    bool HasActiveTransaction();
    std::unique_ptr<QueryResult> Query(const std::string &);
    std::unique_ptr<QueryResult> Submit(const std::string &, vector<Value> &, const QueryParameters & = {});
    std::unique_ptr<PreparedStatement> Prepare(const std::string &);
};
}
#endif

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

void check_items(void *client) {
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
        function->call = [&db, run](Input &in, ExpressionState &, Vector &out) {
            auto &buffer = *in.columns.at(0).buffer;
            auto input = static_cast<Text *>(buffer.data());
            auto output = static_cast<int64_t *>(out.buffer->data());
            for (uint64_t i = 0; i < in.count; ++i)
                output[i] = run(db, input[buffer.encoding == 2 ? 0 : i].get());
        };
        Create create;
        create.name = name;
        create.path = {"main", name};
        create.functions.push_back(function);
        at<Register>(at<void *>(schema), (legacy ? 21 : 22) * 8)(schema, {}, create);
    };
    publish("cpp_query", execute);
    publish("cpp_prepared", prepared);
}
