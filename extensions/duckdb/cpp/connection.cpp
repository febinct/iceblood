#include "connection.hpp"
#include "catalog.hpp"
#include "context.hpp"
#include "config_services.hpp"
#include "engine_services.hpp"
#include "vectors.hpp"
#include "wire.hpp"
#include <algorithm>
#include <optional>
#include <unordered_map>

namespace ibcpp {
Query::Query(const std::string &sql, bool read_only) {
    if (read_only) ipc::table_plan(sql, true, response.result);
    else ipc::query(sql, response.result);
    const auto &s = data().schema;
    if (s.type_count) schema.shapes.assign(s.types, s.types + s.type_count);
    for (uint64_t i = 0; i < s.count; ++i) {
        names.emplace_back(s.columns[i].name);
        types.push_back(make_type(schema, s.columns[i].type));
    }
}

Value Query::value(uint64_t column, uint64_t row) const {
    if (column >= types.size() || row >= count()) throw std::out_of_range("query value out of bounds");
    return make_value(types[column], data().columns[column], row);
}

void *Query::chunk(uint64_t offset, uint64_t n) const {
    if (offset > count() || n > count() - offset) throw std::out_of_range("query chunk out of bounds");
    return Chunk(schema, data().columns, types.size(), n, offset).detach();
}
}

// The worker exports these methods for packages importing the C++ API.
// Packages linked with their own database code resolve their own symbols
// first. Their nonvirtual Connection::Query cannot call us.
namespace duckdb {
#define EXPORT __attribute__((visibility("default")))
using ibcpp::at;
using std::string;
using std::vector;
using std::unique_ptr;

struct DatabaseInstance;
struct DuckDB { std::shared_ptr<DatabaseInstance> instance; };
struct ExtensionLoader {
    DatabaseInstance *db;
    EXPORT DatabaseInstance &GetDatabaseInstance() const;
};
DatabaseInstance &ExtensionLoader::GetDatabaseInstance() const { return *db; }

// Inline unique_ptr, vector and optional_idx accessors use these reporters.
[[noreturn]] EXPORT void ThrowNullUniquePtrDereference() { throw std::runtime_error("null query object"); }
[[noreturn]] EXPORT void ThrowVectorIndexOutOfBounds(uint64_t, uint64_t) {
    throw std::out_of_range("query vector index out of bounds");
}
struct optional_idx {
    [[noreturn]] EXPORT static void ThrowNotSet();
};
void optional_idx::ThrowNotSet() { throw std::runtime_error("missing query index"); }

struct Value : ibcpp::Value {
    explicit Value(ibcpp::Value v) : ibcpp::Value(std::move(v)) {}
    EXPORT ~Value();
    template<class T> EXPORT T GetValue() const;
};
Value::~Value() = default;
static_assert(sizeof(Value) == 48);

template<class T, uint8_t id> T scalar(const Value &v) {
    if (v.is_null || v.type.id() != id)
        throw std::runtime_error("query value must be non-NULL and match the requested type");
    T result;
    std::memcpy(&result, &v.data, sizeof(T));
    return result;
}
#define GET(T, id) template<> EXPORT T Value::GetValue<T>() const { return scalar<T, id>(*this); }
GET(bool, 10)
GET(int8_t, 11)
GET(int16_t, 12)
GET(int32_t, 13)
GET(int64_t, 14)
GET(float, 22)
GET(double, 23)
GET(uint8_t, 28)
GET(uint16_t, 29)
GET(uint32_t, 30)
GET(uint64_t, 31)
#undef GET
template<> EXPORT string Value::GetValue<string>() const {
    if (is_null || type.id() != 25) throw std::runtime_error("query value must be a non-NULL VARCHAR");
    return bytes();
}

struct DataChunk {
    alignas(8) std::byte storage[64];
    EXPORT ~DataChunk();
    EXPORT void Flatten();
    EXPORT uint64_t DeriveSize() const;
    EXPORT Value GetValue(uint64_t col, uint64_t row) const;
};
DataChunk::~DataChunk() { ibcpp::destroy_chunk(this); }
// Query::chunk constructs flat buffers and always sets cardinality.
void DataChunk::Flatten() {}
uint64_t DataChunk::DeriveSize() const { return at<std::optional<uint64_t>>(this, 24).value(); }
Value DataChunk::GetValue(uint64_t col, uint64_t row) const {
    return Value(ibcpp::chunk_value(this, col, row));
}

struct Properties {
    std::unordered_map<string, uint64_t> reads, writes;
    bool requires_transaction = true, bound = true;
    uint8_t result_type = 0;
    uint64_t parameters = 0;
    bool rebind = false;
};
struct Error {
    bool set = false;
    uint8_t type = 0;
    string raw, message;
    std::unordered_map<string, string> extra;
};
static_assert(sizeof(Properties) == 136 && sizeof(Error) == 128);

struct Identifier { string name; };
struct BaseQueryResult {
    uint8_t statement = 1; // SELECT
    Properties properties;
    vector<ibcpp::LogicalType> types;
    vector<Identifier> names;
    bool metadata = true, success = true;
    Error error;

    virtual ~BaseQueryResult() = default;
    EXPORT bool MetadataAvailable() const;
    EXPORT uint8_t GetStatementType() const;
    EXPORT const Properties &GetStatementProperties() const;
    EXPORT const vector<ibcpp::LogicalType> &GetTypes() const;
    EXPORT const vector<Identifier> &GetNames() const;
    EXPORT uint64_t ColumnCount() const;
    EXPORT bool HasError() const;
    EXPORT const string &GetError() const;
    EXPORT const uint8_t &GetErrorType() const;
    EXPORT const Error &GetErrorObject() const;
    EXPORT Error &GetErrorObject();
    [[noreturn]] EXPORT void ThrowError(const string &prefix) const;
    EXPORT void ThrowIfError(const string &prefix) const;
};
static_assert(sizeof(BaseQueryResult) == 336);
bool BaseQueryResult::MetadataAvailable() const { return metadata; }
uint8_t BaseQueryResult::GetStatementType() const { return statement; }
const Properties &BaseQueryResult::GetStatementProperties() const { return properties; }
const vector<ibcpp::LogicalType> &BaseQueryResult::GetTypes() const { return types; }
const vector<Identifier> &BaseQueryResult::GetNames() const { return names; }
uint64_t BaseQueryResult::ColumnCount() const { return types.size(); }
bool BaseQueryResult::HasError() const { return !success; }
const string &BaseQueryResult::GetError() const { return error.message; }
const uint8_t &BaseQueryResult::GetErrorType() const { return error.type; }
const Error &BaseQueryResult::GetErrorObject() const { return error; }
Error &BaseQueryResult::GetErrorObject() { return error; }
void BaseQueryResult::ThrowError(const string &prefix) const { throw std::runtime_error(prefix + error.message); }
void BaseQueryResult::ThrowIfError(const string &prefix) const { if (!success) ThrowError(prefix); }

struct ClientProperties {
    string timezone = "UTC";
    uint8_t offsets = 0;
    bool list_view = false, string_view = false, lossless = false;
    uint8_t version = 10;
    void *client = nullptr;
};

struct QueryResult : BaseQueryResult {
    ClientProperties client_properties;
    unique_ptr<QueryResult> next;
    std::shared_ptr<void> context, buffer, format, format_state;
    struct Cursor {
        ibcpp::Query query;
        uint64_t offset = 0;
        explicit Cursor(const string &sql) : query(sql) {}
    };
    unique_ptr<Cursor> cursor;

    explicit QueryResult(const string &sql) {
        try {
            cursor = std::make_unique<Cursor>(sql);
            for (auto &name : cursor->query.names) names.push_back({name});
            types = cursor->query.types;
        } catch (const std::exception &e) {
            statement = 0;
            success = false;
            error = {true, 32, e.what(), e.what(), {}}; // INVALID_INPUT
        }
    }
    EXPORT ~QueryResult() override;
    EXPORT void Complete();
    EXPORT void Materialize();
    EXPORT bool IsOpen();
    EXPORT void Close();
    EXPORT uint64_t RowCount();
    EXPORT const Identifier &ColumnName(uint64_t index) const;
    EXPORT unique_ptr<DataChunk> FetchRaw();
};
static_assert(sizeof(QueryResult) == 464);
QueryResult::~QueryResult() = default;
// The host returns a detached, already complete result.
void QueryResult::Complete() {}
void QueryResult::Materialize() {}
bool QueryResult::IsOpen() { return false; }
void QueryResult::Close() {}
uint64_t QueryResult::RowCount() { return success ? cursor->query.count() : 0; }
const Identifier &QueryResult::ColumnName(uint64_t index) const { return names.at(index); }
unique_ptr<DataChunk> QueryResult::FetchRaw() {
    ThrowIfError("");
    auto remaining = RowCount() - cursor->offset;
    if (!remaining) return {};
    auto n = std::min<uint64_t>(remaining, 2048);
    auto chunk = cursor->query.chunk(cursor->offset, n);
    cursor->offset += n;
    return unique_ptr<DataChunk>(static_cast<DataChunk *>(chunk));
}

struct QueryParameters {
    void *args;
    std::shared_ptr<void> format;
};
struct ClientContext {
    EXPORT unique_ptr<QueryResult> Query(const string &sql, QueryParameters parameters);
    EXPORT uint8_t TryGetCurrentSetting(const Identifier &, Value &) const;

    ibcpp::Module &module() const { return ibcpp::connection_module(at<std::shared_ptr<void>>(this, 16).get()); }
};

uint8_t ClientContext::TryGetCurrentSetting(const Identifier &key, Value &result) const {
    return ibcpp::lookup_setting(module(), key.name, result, const_cast<ClientContext *>(this));
}

unique_ptr<QueryResult> ClientContext::Query(const string &sql, QueryParameters parameters) {
    if (parameters.args || parameters.format)
        throw std::runtime_error("nested SQL parameters and alternate result formats are unsupported");
    auto scope = ibcpp::begin_callback_query(module(), this);
    auto result = std::make_unique<QueryResult>(sql);
    ibcpp::end_callback_query(scope, result->HasError() ? result->GetError().c_str() : nullptr);
    return result;
}

struct Connection {
    std::shared_ptr<void> context;
    uint64_t id = 0;

    EXPORT explicit Connection(DatabaseInstance &db);
    EXPORT explicit Connection(DuckDB &db);
    EXPORT Connection(Connection &&) noexcept;
    EXPORT Connection &operator=(Connection &&) noexcept;
    EXPORT ~Connection();
    EXPORT static Connection CreateInternal(DatabaseInstance &db);
    EXPORT static Connection CreateInternal(ClientContext &client);
    EXPORT unique_ptr<QueryResult> Query(const string &sql);
};
static_assert(sizeof(Connection) == 24);

Connection::Connection(DatabaseInstance &db) {
    auto &module = ibcpp::connection_module(&db);
    auto owner = std::make_shared<ibcpp::Context>(module, ibcpp::Context::Role::connection);
    context = std::shared_ptr<void>(owner, owner->client());
    id = at<uint64_t>(context.get(), module.version == "v2.0.0" ? 792 : 816);
}
Connection::Connection(DuckDB &db) : Connection(*db.instance) {}
Connection::Connection(Connection &&) noexcept = default;
Connection &Connection::operator=(Connection &&) noexcept = default;
Connection::~Connection() = default;
Connection Connection::CreateInternal(DatabaseInstance &db) {
    Connection conn(db);
    const auto &module = ibcpp::connection_module(&db);
    at<uint8_t>(conn.context.get(), module.version == "v2.0.0" ? 800 : 824) = 1;
    return conn;
}
Connection Connection::CreateInternal(ClientContext &client) {
    auto db = at<std::shared_ptr<DatabaseInstance>>(&client, 16);
    auto result = CreateInternal(*db);
    if (ibcpp::connection_module(db.get()).version == "v2.0.1") {
        auto base = at<std::shared_ptr<void>>(&client, 56);
        at<std::shared_ptr<void>>(result.context.get(), 56) = base ? base : at<std::weak_ptr<void>>(&client).lock();
        at<uint64_t>(result.context.get(), 72) = at<uint64_t>(&client, 72) + 1;
    }
    return result;
}
unique_ptr<QueryResult> Connection::Query(const string &sql) {
    if (!context) throw std::runtime_error("missing SQL connection");
    return static_cast<ClientContext *>(context.get())->Query(sql, {});
}
#undef EXPORT
}
