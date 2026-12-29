#include "connection.hpp"
#include "catalog.hpp"
#include "client_services.hpp"
#include "statements.hpp"
#include "context.hpp"
#include "config_services.hpp"
#include "constants.hpp"
#include "engine_services.hpp"
#include "parser.hpp"
#include "resources.hpp"
#include "vectors.hpp"
#include "wire.hpp"
#include <algorithm>
#include <optional>
#include <unordered_map>

namespace ibcpp {
Query::Query(const std::string &sql, bool read_only) {
    if (read_only) ipc::table_plan(sql, true, response.result);
    else ipc::query(sql, response.result);
    read_schema();
}

Query::Query(const std::string &sql, const std::vector<Value> &arguments, bool describe) {
    if (arguments.size() > 65535) throw std::runtime_error("too many nested SQL parameters");
    struct Slot {
        union {
            ib_wide number;
            ib_interval interval;
            ib_string text;
        };
        uint8_t valid;
    };
    std::vector<Slot> slots(arguments.size());
    std::vector<ib_vector> params(arguments.size());
    // Use the same lane widening, UUID and string packing as callback
    // results. Release the string owner after the synchronous wire call.
    struct Output : ib_call {
        Output() : ib_call{} { count = 1; }
        ~Output() { if (release) release(owner); }
    } call;
    Module local;
    for (size_t i = 0; i < arguments.size(); ++i) {
        auto &value = arguments[i];
        auto &param = params[i];
        param = {IB_INTEGER, &slots[i], &slots[i].valid};
        // The host binds SQL NULL independently of the slot type.
        if (value.is_null) continue;
        param.type = read_type(local, &value.type);
        if (param.type >= IB_NESTED(0)) throw std::runtime_error("nested SQL requires scalar parameters");
        call.out = &param;
        Chunk({value}).project(call, 0, 0, value.type);
    }
    ipc::query_params(sql, params.size(), params.data(), describe, response.result);
    read_schema();
}

void Query::read_schema() {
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

// A strong export in the worker and a weak import in iceblood_duckdb.h
// let the same package load in Iceblood and in an upstream host.
extern "C" __attribute__((visibility("default"))) const ib_host *iceblood_duckdb_host_v1() {
    return ibcpp::ipc::query_host();
}

// The worker exports these methods for packages importing the C++ API.
// Packages linked with their own database code resolve their own symbols
// first. Their nonvirtual Connection::Query cannot call us.
namespace duckdb {
#define EXPORT __attribute__((visibility("default")))
using ibcpp::at;
using std::string;
// These parameter types participate in the exported C++ symbol names.
template<class T, bool safe = true, class Allocator = std::allocator<T>>
struct vector : std::vector<T, Allocator> {};
using Values = std::vector<ibcpp::Value>;
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
template<class T, class D = std::default_delete<T>, bool = true> struct unique_ptr { std::unique_ptr<T, D> value; };
struct ResultFormat;
using Format = shared_ptr<ResultFormat>;
using Parsed = unique_ptr<SQLStatement>;

DuckDB::DuckDB(DatabaseInstance &db) : instance(ibcpp::connection_module(&db).catalog, &db) {}
DuckDB::~DuckDB() = default;
bool DuckDB::ExtensionIsLoaded(const string &name) { return instance->ExtensionIsLoaded(name); }
uint64_t DuckDB::NumberOfThreads() { return 1; } // The worker executes one request synchronously.
uint64_t DuckDB::StandardVectorSize() { return 2048; }

DatabaseInstance &ExtensionLoader::GetDatabaseInstance() const { return *db; }

// Inline unique_ptr, vector and optional_idx accessors use these reporters.
[[noreturn]] EXPORT void ThrowNullSharedPtrDereference() { throw std::runtime_error("null shared query object"); }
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
    EXPORT Value(const Value &);
    EXPORT Value(Value &&) noexcept;
    EXPORT Value &operator=(const Value &);
    EXPORT Value &operator=(Value &&) noexcept;
    EXPORT Value(string);
    EXPORT Value(const char *);
    EXPORT Value(std::nullptr_t);
    EXPORT Value(bool);
    EXPORT Value(int32_t);
    EXPORT Value(int64_t);
    EXPORT Value(float);
    EXPORT Value(double);
    EXPORT ~Value();
    EXPORT string ToString() const;
    template<class T> EXPORT T GetValue() const;
    template<class T> EXPORT static Value CreateValue(T);
    EXPORT static Value BOOLEAN(bool);
    EXPORT static Value TINYINT(int8_t);
    EXPORT static Value SMALLINT(int16_t);
    EXPORT static Value INTEGER(int32_t);
    EXPORT static Value BIGINT(int64_t);
    EXPORT static Value UTINYINT(uint8_t);
    EXPORT static Value USMALLINT(uint16_t);
    EXPORT static Value UINTEGER(uint32_t);
    EXPORT static Value UBIGINT(uint64_t);
    EXPORT static Value FLOAT(float);
    EXPORT static Value DOUBLE(double);
};
Value::Value(const Value &) = default;
Value::Value(Value &&) noexcept = default;
Value &Value::operator=(const Value &) = default;
Value &Value::operator=(Value &&) noexcept = default;
Value::~Value() = default;
string Value::ToString() const { return ibcpp::render_scalar(*this); }
Value::Value(std::nullptr_t) { type = ibcpp::make_type({}, IB_VARCHAR); }
Value::Value(string value) : Value(nullptr) { set_bytes(std::move(value)); }
Value::Value(const char *value) : Value(string(value ? value : "")) {}
template<> EXPORT Value Value::CreateValue<string>(string value) { return Value(std::move(value)); }
template<> EXPORT Value Value::CreateValue<const char *>(const char *value) { return Value(value); }
template<> EXPORT Value Value::CreateValue<Value>(Value value) { return value; }

#define NUMBER(T, name, tag) \
    Value Value::name(T n) { \
        ibcpp::Value value{ibcpp::make_type({}, tag), false}; \
        std::memcpy(&value.data, &n, sizeof(n)); \
        return Value(std::move(value)); \
    } \
    template<> EXPORT Value Value::CreateValue<T>(T n) { return name(n); }
NUMBER(bool, BOOLEAN, IB_BOOL)
NUMBER(int8_t, TINYINT, IB_TINYINT)
NUMBER(int16_t, SMALLINT, IB_SMALLINT)
NUMBER(int32_t, INTEGER, IB_INTEGER)
NUMBER(int64_t, BIGINT, IB_BIGINT)
NUMBER(uint8_t, UTINYINT, IB_UTINYINT)
NUMBER(uint16_t, USMALLINT, IB_USMALLINT)
NUMBER(uint32_t, UINTEGER, IB_UINTEGER)
NUMBER(uint64_t, UBIGINT, IB_UBIGINT)
NUMBER(float, FLOAT, IB_FLOAT)
NUMBER(double, DOUBLE, IB_DOUBLE)
#undef NUMBER
Value::Value(bool v) : Value(BOOLEAN(v)) {}
Value::Value(int32_t v) : Value(INTEGER(v)) {}
Value::Value(int64_t v) : Value(BIGINT(v)) {}
Value::Value(float v) : Value(FLOAT(v)) {}
Value::Value(double v) : Value(DOUBLE(v)) {}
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

// GetRows returns by value. The caller can move, iterate and destroy the
// result inline, including the empty buffer map in its scan state.
struct BufferHandle : ibcpp::FileRead {
    EXPORT ~BufferHandle();
};
BufferHandle::~BufferHandle() {
    if (node && handle) {
        auto *memory = at<void *>(handle.get(), 64);
        ibcpp::unpin_file_buffer(at<void *>(memory, 16), handle);
    }
}

struct ColumnDataRow {
    DataChunk &chunk;
    uint64_t row, base;
    EXPORT Value GetValue(uint64_t col) const;
    EXPORT uint64_t RowIndex() const;
};
Value ColumnDataRow::GetValue(uint64_t col) const { return chunk.GetValue(col, row); }
uint64_t ColumnDataRow::RowIndex() const { return base + row; }

struct ColumnDataRowCollection {
    std::vector<ColumnDataRow> rows;
    std::vector<std::unique_ptr<DataChunk>> chunks;
    std::shared_ptr<void> database;
    std::unordered_map<uint64_t, BufferHandle> handles;
    uint8_t buffer_policy = 2; // DISALLOW_ZERO_COPY
    uint64_t position[4]{};
    uint8_t scan_policy = 2;
    std::vector<uint64_t> columns;

    EXPORT Value GetValue(uint64_t col, uint64_t index) const;
    EXPORT ColumnDataRow &operator[](uint64_t index);
    EXPORT const ColumnDataRow &operator[](uint64_t index) const;
};
static_assert(sizeof(ColumnDataRow) == 24 && sizeof(ColumnDataRowCollection) == 192);
Value ColumnDataRowCollection::GetValue(uint64_t col, uint64_t index) const {
    return rows.at(index).GetValue(col);
}
ColumnDataRow &ColumnDataRowCollection::operator[](uint64_t index) { return rows.at(index); }
const ColumnDataRow &ColumnDataRowCollection::operator[](uint64_t index) const { return rows.at(index); }

struct ColumnDataCollection {
    // Types(), ColumnCount() and Count() are inline. Keep the detached
    // wire result in place of the allocator and use it for random reads.
    std::shared_ptr<ibcpp::Query> query;
    std::vector<ibcpp::LogicalType> types;
    uint64_t count;
    std::byte reserved[72]{};

    ColumnDataCollection(const string &sql, const Values &args)
        : query(std::make_shared<ibcpp::Query>(sql, args, false)), types(query->types), count(query->count()) {}
    EXPORT ~ColumnDataCollection();
    EXPORT Value GetValue(uint64_t col, uint64_t index) const;
    EXPORT ColumnDataRowCollection GetRows() const;
    std::unique_ptr<DataChunk> chunk(uint64_t offset) const {
        if (offset >= count) return {};
        auto data = query->chunk(offset, std::min<uint64_t>(count - offset, 2048));
        return std::unique_ptr<DataChunk>(static_cast<DataChunk *>(data));
    }
};
static_assert(sizeof(ColumnDataCollection) == 120 && offsetof(ColumnDataCollection, count) == 40);
ColumnDataCollection::~ColumnDataCollection() = default;
Value ColumnDataCollection::GetValue(uint64_t col, uint64_t index) const {
    return Value(query->value(col, index));
}
ColumnDataRowCollection ColumnDataCollection::GetRows() const {
    ColumnDataRowCollection result;
    if (count > (1ULL << 30) / sizeof(ColumnDataRow))
        throw std::runtime_error("C++ row index exceeds 1 GiB");
    result.rows.reserve(count);
    for (uint64_t base = 0; base < count; base += 2048) {
        auto &data = *result.chunks.emplace_back(chunk(base));
        auto n = data.DeriveSize();
        for (uint64_t i = 0; i < n; ++i) result.rows.push_back({data, i, base});
    }
    return result;
}

// QueryResult::Collection and TakeCollection cast the last field of the
// result to this type. Taking it also invokes its virtual destructor inline.
struct ChunkRetainedCollection {
    std::unique_ptr<ColumnDataCollection> data;
    uint64_t offset = 0;
    ChunkRetainedCollection(const string &sql, const Values &args)
        : data(std::make_unique<ColumnDataCollection>(sql, args)) {}
    virtual ~ChunkRetainedCollection() = default;
    EXPORT ColumnDataCollection &Get();
    EXPORT std::unique_ptr<ColumnDataCollection> Take();
    EXPORT std::unique_ptr<DataChunk> FetchRaw();
};
ColumnDataCollection &ChunkRetainedCollection::Get() {
    if (!data) throw std::runtime_error("query result collection already taken");
    return *data;
}
std::unique_ptr<ColumnDataCollection> ChunkRetainedCollection::Take() {
    Get();
    return std::move(data);
}
std::unique_ptr<DataChunk> ChunkRetainedCollection::FetchRaw() {
    auto result = Get().chunk(offset);
    if (result) offset += result->DeriveSize();
    return result;
}

struct Properties {
    struct Identity {
        uint64_t oid = UINT64_MAX;
        std::optional<uint64_t> version;
    };
    struct Modification {
        Identity identity;
        uint64_t flags = 0;
    };
    ibcpp::Names<Identity> reads;
    ibcpp::Names<Modification> writes;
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

struct Identifier {
    string name;
    EXPORT uint64_t Hash() const;
};
uint64_t Identifier::Hash() const { return ibcpp::IdentifierHash{}(name); }
EXPORT bool operator==(const Identifier &a, const Identifier &b) {
    return ibcpp::IdentifierEqual{}(a.name, b.name);
}
struct IdentifierHashFunction {
    size_t operator()(const Identifier &id) const { return id.Hash(); }
};
struct IdentifierEquality {
    bool operator()(const Identifier &a, const Identifier &b) const { return a == b; }
};
template<class T> using Named = std::unordered_map<Identifier, T, IdentifierHashFunction, IdentifierEquality>;
struct BoundParameterData { Value value; ibcpp::LogicalType type; };
using Arguments = Named<BoundParameterData>;
struct QueryParameters {
    const Arguments *args = nullptr;
    std::shared_ptr<void> format;
};
static_assert(sizeof(QueryParameters) == 24 && sizeof(BoundParameterData) == 56);

static Values arguments(const QueryParameters &options, const vector<Value> *values) {
    if (options.format) throw std::runtime_error("alternate result formats are unsupported");
    if (values && options.args) throw std::runtime_error("multiple nested SQL argument lists");
    if (values) return {values->begin(), values->end()};
    Values result;
    if (!options.args) return result;
    for (size_t i = 1; i <= options.args->size(); ++i) {
        auto entry = options.args->find({std::to_string(i)});
        if (entry == options.args->end())
            throw std::runtime_error("nested SQL requires consecutive positional parameters");
        result.push_back(entry->second.value);
    }
    return result;
}

struct Statement {
    uint8_t kind, result;
    uint64_t count;
    bool writable = false;

    void describe(Properties &properties) const {
        properties.result_type = result;
        properties.parameters = count;
        // IsReadOnly() is inline and tests the modification map itself.
        // The host identifies writes, but provides no target catalog,
        // catalog version or OID. Use INVALID_CATALOG and unknown identity.
        if (writable) properties.writes.try_emplace("");
    }
};

struct Extraction : ib_query_result {
    Extraction() : ib_query_result{} {}
    ~Extraction() { if (release) release(owner); }
    Extraction(const Extraction &) = delete;

    void validate() const {
        if (schema.count != 3 || !columns || columns[0].type != IB_VARCHAR ||
            columns[1].type != IB_BIGINT || columns[2].type != IB_VARCHAR)
            throw std::runtime_error("invalid nested SQL statement metadata");
        for (uint64_t row = 0; row < count; ++row) {
            for (size_t i = 0; i < 3; ++i)
                if (!columns[i].valid[row]) throw std::runtime_error("missing nested SQL statement metadata");
            if (parameters(row) > 65535) throw std::runtime_error("too many nested SQL parameters");
        }
    }
    uint64_t parameters(uint64_t row) const {
        return static_cast<const uint64_t *>(columns[1].data)[row];
    }
    string text(size_t column, uint64_t row) const {
        auto value = static_cast<const ib_string *>(columns[column].data)[row];
        return string(value.data, value.size);
    }
};

// Use the host parser to count parameters and distinguish a writable
// statement with RETURNING from one producing an affected-row count.
static Statement extract(const string &sql, bool single) {
    Extraction info;
    if (!ibcpp::ipc::extract(sql, info)) {
        // A query-only host predates statement metadata. Plain Query can
        // still execute, but has no reliable type or read-only guarantee.
        if (!single) return {0, 0, 0, true};
        throw std::runtime_error("host SQL extraction unavailable");
    }
    if (!info.count || (single && info.count != 1))
        throw std::runtime_error("expected exactly one SQL statement");
    info.validate();
    auto i = info.count - 1;
    auto name = info.text(2, i);
    auto suffix = name.find("_RETURNING");
    if (suffix != string::npos) name.resize(suffix);
    static const std::unordered_map<string, Statement> kinds = {
        {"SELECT", {1, 0, 0}}, {"SELECT_WRITABLE", {1, 0, 0, true}}, {"INSERT", {2, 1, 0}}, {"UPDATE", {3, 1, 0}}, {"CREATE", {4, 2, 0}},
        {"CTAS", {4, 1, 0}}, {"DELETE", {5, 1, 0}}, {"PREPARE", {6, 2, 0}}, {"EXECUTE", {7, 0, 0}},
        {"ALTER", {8, 2, 0}}, {"TRANSACTION", {9, 2, 0}}, {"COPY", {10, 1, 0}}, {"EXPLAIN", {14, 0, 0}},
        {"DROP", {15, 2, 0}}, {"EXPORT", {16, 2, 0}}, {"CALL", {19, 0, 0}}, {"SET", {20, 2, 0}},
        {"ATTACH", {25, 2, 0}}, {"DETACH", {26, 2, 0}}, {"COPY_DATABASE", {28, 2, 0}}, {"MERGE_INTO", {30, 1, 0}}
    };
    auto statement = kinds.at(name);
    for (size_t row = 0; row < info.count; ++row) {
        auto kind = info.text(2, row);
        if (kind != "SELECT" && kind != "EXPLAIN") statement.writable = true;
    }
    statement.count = info.parameters(i);
    if (suffix != string::npos) statement.result = 0;
    return statement;
}

struct BaseQueryResult {
    uint8_t statement = 1; // SELECT
    Properties properties;
    std::vector<ibcpp::LogicalType> types;
    std::vector<Identifier> names;
    bool metadata = true, success = true;
    Error error;

    virtual ~BaseQueryResult() = default;
    EXPORT bool MetadataAvailable() const;
    EXPORT uint8_t GetStatementType() const;
    EXPORT const Properties &GetStatementProperties() const;
    EXPORT const std::vector<ibcpp::LogicalType> &GetTypes() const;
    EXPORT const std::vector<Identifier> &GetNames() const;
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
const std::vector<ibcpp::LogicalType> &BaseQueryResult::GetTypes() const { return types; }
const std::vector<Identifier> &BaseQueryResult::GetNames() const { return names; }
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
    std::unique_ptr<QueryResult> next;
    std::shared_ptr<void> context, buffer, format, format_state;
    std::unique_ptr<ChunkRetainedCollection> collection;

    explicit QueryResult(const string &message) {
        statement = 0;
        success = false;
        error = {true, 32, message, message, {}}; // INVALID_INPUT
    }
    QueryResult(const string &sql, Statement info, const Values &args) {
        if (info.count != args.size()) throw std::runtime_error("nested SQL parameter count mismatch");
        statement = info.kind;
        info.describe(properties);
        collection = std::make_unique<ChunkRetainedCollection>(sql, args);
        if (info.writable) ibcpp::ipc::invalidate_catalog();
        for (auto &name : collection->Get().query->names) names.push_back({name});
        types = collection->Get().types;
    }
    EXPORT uint8_t Poll();
    EXPORT uint8_t ExecuteTask();
    EXPORT void WaitForTask();
    EXPORT ~QueryResult() override;
    EXPORT void Complete();
    EXPORT void Materialize();
    EXPORT bool IsOpen();
    EXPORT void Close();
    EXPORT void PrepareCollected(const char *expected);
    EXPORT uint64_t RowCount();
    EXPORT const Identifier &ColumnName(uint64_t index) const;
    EXPORT std::unique_ptr<DataChunk> FetchRaw();
};
static_assert(sizeof(QueryResult) == 464);
QueryResult::~QueryResult() = default;
// The host returns a detached, already complete result.
uint8_t QueryResult::Poll() { return success ? 4 : 5; } // FINISHED or EXECUTION_ERROR
uint8_t QueryResult::ExecuteTask() { ThrowIfError(""); return Poll(); }
void QueryResult::WaitForTask() {}
void QueryResult::Complete() {}
void QueryResult::Materialize() {}
bool QueryResult::IsOpen() { return false; }
void QueryResult::Close() {}
void QueryResult::PrepareCollected(const char *expected) {
    ThrowIfError("");
    if (!expected || std::strcmp(expected, "chunk")) throw std::runtime_error("unsupported query result format");
    if (!collection) throw std::runtime_error("query result collection already taken");
}
uint64_t QueryResult::RowCount() {
    if (!success) return 0;
    PrepareCollected("chunk");
    return collection->Get().count;
}
const Identifier &QueryResult::ColumnName(uint64_t index) const { return names.at(index); }
std::unique_ptr<DataChunk> QueryResult::FetchRaw() {
    PrepareCollected("chunk");
    return collection->FetchRaw();
}

struct PreparedStatement;
using Result = std::unique_ptr<QueryResult>;
using Prepared = std::unique_ptr<PreparedStatement>;

// Render the current tree, not SQLStatement::query, which can contain an
// entire script or the text preceding a package rewrite. The host parser
// must independently recognize a single statement of the same kind.
static string render(const Parsed &stmt) {
    if (!stmt.value) throw std::runtime_error("missing nested SQL statement");
    return stmt.value->ToString();
}

static Statement inspect(const string &sql, bool single, const Parsed *stmt) {
    auto info = extract(sql, single || stmt);
    if (stmt && info.kind != stmt->value->kind)
        throw std::runtime_error("rendered SQL statement type mismatch");
    return info;
}

struct StatementParameter {
    Identifier identifier;
    uint64_t index;
    ibcpp::LogicalType type;
};
struct StatementSignature {
    std::vector<Identifier> names;
    std::vector<ibcpp::LogicalType> types;
    std::vector<StatementParameter> parameters;
    Properties properties;
    bool metadata_deferred = false;

    StatementSignature() = default;
    StatementSignature(StatementSignature &&) = default;
    EXPORT ~StatementSignature();
};
StatementSignature::~StatementSignature() = default;
static_assert(sizeof(StatementParameter) == 48 && sizeof(StatementSignature) == 216);

// Describe against the current snapshot. The host reports result types,
// but no inferred parameter types. Keep the inputs UNKNOWN and rebind
// with concrete values on execution, including after a schema change.
static void describe(const string &sql, Statement info, Properties &properties,
                     std::vector<Identifier> &names, std::vector<ibcpp::LogicalType> &types) {
    ibcpp::Query description(sql, Values(info.count), true);
    info.describe(properties);
    properties.bound = info.count == 0;
    properties.rebind = true;
    types = std::move(description.types);
    for (auto &name : description.names) names.push_back({std::move(name)});
}

struct ClientContext {
    EXPORT Result Query(const string &sql, QueryParameters parameters);
    EXPORT Result Query(const string &, Format);
    EXPORT Result Query(Parsed, Format);
    EXPORT Result Query(Parsed, const QueryParameters &);
    EXPORT Result Submit(const string &, Format);
    EXPORT Result Submit(Parsed, Format);
    EXPORT Result Submit(Parsed, const QueryParameters &);
    EXPORT Result Submit(Parsed, Arguments &, QueryParameters);
    EXPORT Result RunInternalStatement(Parsed, const QueryParameters &);
    EXPORT Result SubmitInternalStatement(Parsed, const QueryParameters &);
    EXPORT StatementSignature BindStatement(Parsed);
    EXPORT Prepared Prepare(Parsed);
    EXPORT Result Submit(const string &sql, const QueryParameters &parameters);
    EXPORT Result Submit(const string &sql, Arguments &values, QueryParameters parameters);
    EXPORT Prepared Prepare(const string &sql);
    EXPORT uint8_t TryGetCurrentSetting(const Identifier &, Value &) const;
    EXPORT uint64_t GetConnectionId() const;
    EXPORT void RunFunctionInTransaction(const std::function<void()> &, bool);
    EXPORT void *GetLogger() const;

    ibcpp::Module &module() const { return ibcpp::connection_module(at<std::shared_ptr<void>>(this, 16).get()); }
    Result run(const string &, const QueryParameters &, bool single, const vector<Value> *values = nullptr,
               const Statement *prepared = nullptr, const Parsed *parsed = nullptr);
    Prepared prepare(const string &, const Parsed *);
};

uint64_t ClientContext::GetConnectionId() const { return ibcpp::connection_id(module(), this); }
void *ClientContext::GetLogger() const { return ibcpp::client_logger(module(), this); }

void ClientContext::RunFunctionInTransaction(const std::function<void()> &callback, bool) {
    ibcpp::run_catalog_callback(module(), this, callback);
}

uint8_t ClientContext::TryGetCurrentSetting(const Identifier &key, Value &result) const {
    return ibcpp::lookup_setting(module(), key.name, result, const_cast<ClientContext *>(this));
}

Result ClientContext::run(const string &sql, const QueryParameters &parameters, bool single,
                          const vector<Value> *values, const Statement *prepared, const Parsed *parsed) {
    std::shared_ptr<void> scope;
    Result result;
    try {
        scope = ibcpp::begin_callback_query(module(), this);
        auto args = arguments(parameters, values);
        auto rendered = parsed ? render(*parsed) : string{};
        auto &source = parsed ? rendered : sql;
        auto info = prepared ? *prepared : inspect(source, single || !args.empty(), parsed);
        result = std::make_unique<QueryResult>(source, info, args);
    } catch (const std::exception &e) {
        result = std::make_unique<QueryResult>(e.what());
    }
    try {
        if (scope) ibcpp::end_callback_query(scope, result->HasError() ? result->GetError().c_str() : nullptr);
    } catch (const std::exception &e) {
        // A successful write is pending in the outer callback. Propagate
        // its observer failure to the host so those writes roll back.
        if (!result->properties.writes.empty()) throw;
        if (!result->HasError()) return std::make_unique<QueryResult>(e.what());
    }
    return result;
}
Result ClientContext::Query(const string &sql, QueryParameters parameters) {
    return run(sql, parameters, false);
}
Result ClientContext::Submit(const string &sql, const QueryParameters &parameters) {
    return run(sql, parameters, true);
}
Result ClientContext::Submit(const string &sql, Arguments &values, QueryParameters parameters) {
    parameters.args = &values;
    return run(sql, parameters, true);
}

Result ClientContext::Query(const string &sql, Format format) {
    return run(sql, {nullptr, std::move(format.value)}, false);
}
Result ClientContext::Query(Parsed stmt, Format format) {
    return run({}, {nullptr, std::move(format.value)}, true, nullptr, nullptr, &stmt);
}
Result ClientContext::Query(Parsed stmt, const QueryParameters &parameters) {
    return run({}, parameters, true, nullptr, nullptr, &stmt);
}
Result ClientContext::Submit(const string &sql, Format format) {
    return run(sql, {nullptr, std::move(format.value)}, true);
}
Result ClientContext::Submit(Parsed stmt, Format format) {
    return Query(std::move(stmt), std::move(format));
}
Result ClientContext::Submit(Parsed stmt, const QueryParameters &parameters) {
    return Query(std::move(stmt), parameters);
}
Result ClientContext::Submit(Parsed stmt, Arguments &values, QueryParameters parameters) {
    parameters.args = &values;
    return Query(std::move(stmt), parameters);
}

Result ClientContext::RunInternalStatement(Parsed stmt, const QueryParameters &parameters) {
    return Query(std::move(stmt), parameters);
}
Result ClientContext::SubmitInternalStatement(Parsed stmt, const QueryParameters &parameters) {
    return Submit(std::move(stmt), parameters);
}

StatementSignature ClientContext::BindStatement(Parsed stmt) {
    StatementSignature signature;
    // Binding borrows a catalog transaction and emits no query events.
    RunFunctionInTransaction([&] {
        auto sql = render(stmt);
        auto info = inspect(sql, true, &stmt);
        auto &params = stmt.value->parameters;
        if (params.size() != info.count)
            throw std::runtime_error("binding requires consecutive positional parameters");
        for (auto &p : params)
            if (!p.second || p.second > info.count || p.first != std::to_string(p.second))
                throw std::runtime_error("binding requires consecutive positional parameters");
        describe(sql, info, signature.properties, signature.names, signature.types);
        signature.metadata_deferred = info.count != 0;
        for (uint64_t i = 1; i <= info.count; ++i)
            signature.parameters.push_back({{std::to_string(i)}, i, ibcpp::unknown_type()});
    }, false);
    return signature;
}

// The host describes a query without running it. Rebind on each execution
// so a changed catalog or argument type is visible to the binder.
struct PreparedStatement {
    std::weak_ptr<void> context;
    string name, query;
    bool success = false;
    Error error;
    std::vector<Identifier> names;
    std::vector<ibcpp::LogicalType> types;
    uint8_t kind = 0;
    Properties properties;
    Named<uint64_t> positions;
    Named<ibcpp::LogicalType> expected;
    void *written = nullptr;

    explicit PreparedStatement(const string &sql) : query(sql) {}
    EXPORT ~PreparedStatement();
    EXPORT bool HasError() const;
    EXPORT const string &GetError();
    EXPORT Error &GetErrorObject();
    EXPORT std::shared_ptr<void> TryGetContext() const;
    EXPORT const string &GetName() const;
    EXPORT const string &GetQuery() const;
    EXPORT bool MetadataAvailable() const;
    EXPORT uint64_t ColumnCount() const;
    EXPORT uint8_t GetStatementType() const;
    EXPORT const Properties &GetStatementProperties() const;
    EXPORT const std::vector<ibcpp::LogicalType> &GetTypes() const;
    EXPORT const std::vector<Identifier> &GetNames() const;
    EXPORT const Named<uint64_t> &GetNamedParameterMap() const;
    EXPORT uint64_t GetParameterCount() const;
    EXPORT Result Execute(vector<Value> &, const QueryParameters &);
    EXPORT Result Execute(Arguments &, const QueryParameters &);
    EXPORT Result Submit(vector<Value> &, const QueryParameters &);
    EXPORT Result Submit(Arguments &, const QueryParameters &);
    Result run(const QueryParameters &, const vector<Value> *values);
};
static_assert(sizeof(PreparedStatement) == 528);
PreparedStatement::~PreparedStatement() = default;
bool PreparedStatement::HasError() const { return !success; }
const string &PreparedStatement::GetError() { return error.message; }
Error &PreparedStatement::GetErrorObject() { return error; }
std::shared_ptr<void> PreparedStatement::TryGetContext() const { return context.lock(); }
const string &PreparedStatement::GetName() const { return name; }
const string &PreparedStatement::GetQuery() const { return query; }
bool PreparedStatement::MetadataAvailable() const { return success && properties.bound; }
uint64_t PreparedStatement::ColumnCount() const { return types.size(); }
uint8_t PreparedStatement::GetStatementType() const { return kind; }
const Properties &PreparedStatement::GetStatementProperties() const { return properties; }
const std::vector<ibcpp::LogicalType> &PreparedStatement::GetTypes() const { return types; }
const std::vector<Identifier> &PreparedStatement::GetNames() const { return names; }
const Named<uint64_t> &PreparedStatement::GetNamedParameterMap() const { return positions; }
uint64_t PreparedStatement::GetParameterCount() const { return positions.size(); }

Prepared ClientContext::Prepare(const string &sql) {
    return prepare(sql, nullptr);
}
Prepared ClientContext::Prepare(Parsed stmt) {
    return prepare({}, &stmt);
}
Prepared ClientContext::prepare(const string &sql, const Parsed *parsed) {
    auto result = std::make_unique<PreparedStatement>(sql);
    std::shared_ptr<void> scope;
    try {
        scope = ibcpp::begin_callback_query(module(), this);
        if (parsed) result->query = render(*parsed);
        auto info = inspect(result->query, true, parsed);
        result->kind = info.kind;
        describe(result->query, info, result->properties, result->names, result->types);
        for (uint64_t i = 1; i <= info.count; ++i)
            result->positions.emplace(Identifier{std::to_string(i)}, i);
        result->context = at<std::weak_ptr<void>>(this);
        result->success = true;
    } catch (const std::exception &e) {
        result->error = {true, 32, e.what(), e.what(), {}};
    }
    try {
        if (scope) ibcpp::end_callback_query(scope, result->HasError() ? result->GetError().c_str() : nullptr);
    } catch (const std::exception &e) {
        if (!result->HasError()) {
            result = std::make_unique<PreparedStatement>(sql);
            result->error = {true, 32, e.what(), e.what(), {}};
        }
    }
    return result;
}

Result PreparedStatement::run(const QueryParameters &parameters, const vector<Value> *values) {
    if (!success) return std::make_unique<QueryResult>(error.message);
    auto client = context.lock();
    if (!client) return std::make_unique<QueryResult>("prepared statement connection was closed");
    Statement info{kind, properties.result_type, properties.parameters, !properties.writes.empty()};
    return static_cast<ClientContext *>(client.get())->run(query, parameters, true, values, &info);
}
Result PreparedStatement::Execute(vector<Value> &values, const QueryParameters &parameters) {
    return run(parameters, &values);
}
Result PreparedStatement::Execute(Arguments &values, const QueryParameters &parameters) {
    return run({&values, parameters.format}, nullptr);
}
Result PreparedStatement::Submit(vector<Value> &values, const QueryParameters &parameters) {
    return Execute(values, parameters);
}
Result PreparedStatement::Submit(Arguments &values, const QueryParameters &parameters) {
    return Execute(values, parameters);
}

struct Connection {
    std::shared_ptr<void> context;
    uint64_t id = 0;

    Connection(DatabaseInstance &db, bool internal, ClientContext *parent);
    EXPORT explicit Connection(DatabaseInstance &db);
    EXPORT explicit Connection(DuckDB &db);
    EXPORT Connection(Connection &&) noexcept;
    EXPORT Connection &operator=(Connection &&) noexcept;
    EXPORT ~Connection();
    EXPORT static Connection CreateInternal(DatabaseInstance &db);
    EXPORT static Connection CreateInternal(ClientContext &client);
    EXPORT Result Query(const string &sql);
    EXPORT Result Query(const string &, Format);
    EXPORT Result Query(Parsed, Format);
    EXPORT Result Submit(const string &, Format);
    EXPORT Result Submit(Parsed, Format);
    EXPORT Result Submit(Parsed, const QueryParameters &);
    EXPORT Result Submit(Parsed, Arguments &, const QueryParameters &);
    EXPORT Result Submit(Parsed, vector<Value> &, const QueryParameters &);
    EXPORT Prepared Prepare(Parsed);
    EXPORT Result QueryParamsRecursive(const string &sql, vector<Value> &values);
    EXPORT Result Submit(const string &sql, const QueryParameters &parameters);
    EXPORT Result Submit(const string &sql, Arguments &values, const QueryParameters &parameters);
    EXPORT Result Submit(const string &sql, vector<Value> &values, const QueryParameters &parameters);
    EXPORT Prepared Prepare(const string &sql);
    EXPORT vector<Parsed> ExtractStatements(const string &sql);
    EXPORT vector<Parsed> ExtractStatements(const string &sql, bool);
    EXPORT bool IsAutoCommit();
    EXPORT bool HasActiveTransaction();

    ClientContext &client() const {
        if (!context) throw std::runtime_error("missing SQL connection");
        return *static_cast<ClientContext *>(context.get());
    }
};
static_assert(sizeof(Connection) == 24);

Connection::Connection(DatabaseInstance &db, bool internal, ClientContext *parent) {
    context = ibcpp::make_connection_client(ibcpp::connection_module(&db), id, internal, parent);
}
Connection::Connection(DatabaseInstance &db) : Connection(db, false, nullptr) {}
Connection::Connection(DuckDB &db) : Connection(*db.instance) {}
Connection::Connection(Connection &&other) noexcept { *this = std::move(other); }
Connection &Connection::operator=(Connection &&other) noexcept {
    std::swap(context, other.context);
    std::swap(id, other.id);
    return *this;
}
Connection::~Connection() {
    if (context) ibcpp::close_connection_client(context.get());
}
Connection Connection::CreateInternal(DatabaseInstance &db) {
    return Connection(db, true, nullptr);
}
Connection Connection::CreateInternal(ClientContext &client) {
    auto db = at<std::shared_ptr<DatabaseInstance>>(&client, 16);
    return Connection(*db, true, &client);
}
Result Connection::Query(const string &sql) {
    return client().Query(sql, QueryParameters{});
}
Result Connection::Query(const string &sql, Format format) {
    return client().Query(sql, std::move(format));
}
Result Connection::Query(Parsed stmt, Format format) {
    return client().Query(std::move(stmt), std::move(format));
}
Result Connection::Submit(const string &sql, Format format) {
    return client().Submit(sql, std::move(format));
}
Result Connection::Submit(Parsed stmt, Format format) {
    return client().Submit(std::move(stmt), std::move(format));
}
Result Connection::Submit(Parsed stmt, const QueryParameters &parameters) {
    return client().Submit(std::move(stmt), parameters);
}
Result Connection::Submit(Parsed stmt, Arguments &values, const QueryParameters &parameters) {
    return client().Submit(std::move(stmt), values, parameters);
}
Result Connection::Submit(Parsed stmt, vector<Value> &values, const QueryParameters &parameters) {
    return client().run({}, parameters, true, &values, nullptr, &stmt);
}
Prepared Connection::Prepare(Parsed stmt) {
    return client().Prepare(std::move(stmt));
}
Result Connection::QueryParamsRecursive(const string &sql, vector<Value> &values) {
    return client().run(sql, {}, true, &values);
}
Result Connection::Submit(const string &sql, const QueryParameters &parameters) {
    return client().Submit(sql, parameters);
}
Result Connection::Submit(const string &sql, Arguments &values, const QueryParameters &parameters) {
    return client().Submit(sql, values, parameters);
}
Result Connection::Submit(const string &sql, vector<Value> &values, const QueryParameters &parameters) {
    return client().run(sql, parameters, true, &values);
}
Prepared Connection::Prepare(const string &sql) {
    return client().Prepare(sql);
}
vector<Parsed> Connection::ExtractStatements(const string &sql) {
    return ExtractStatements(sql, true);
}
vector<Parsed> Connection::ExtractStatements(const string &sql, bool) {
    client();
    Extraction info;
    if (!ibcpp::ipc::extract(sql, info)) throw std::runtime_error("host SQL extraction unavailable");
    info.validate();
    // Split without binding, so a later statement may reference a table
    // that does not exist yet. Return only complete trees. A package can
    // inspect, copy and rebind each one after this connection goes away.
    vector<Parsed> result;
    for (uint64_t i = 0; i < info.count; ++i) {
        if (info.text(2, i) != "SELECT")
            throw std::runtime_error("nested SQL extraction requires SELECT statements");
        auto stmt = ibcpp::select_statement(info.text(0, i));
        if (!stmt) throw std::runtime_error("unsupported nested SELECT tree");
        if (stmt->parameters.size() != info.parameters(i))
            throw std::runtime_error("nested SQL extraction requires consecutive positional parameters");
        result.push_back({std::move(stmt)});
    }
    return result;
}
bool Connection::IsAutoCommit() {
    return at<bool>(context.get(), client().module().version == "v2.0.0" ? 568 : 592);
}
bool Connection::HasActiveTransaction() {
    return at<void *>(context.get(), client().module().version == "v2.0.0" ? 576 : 600) != nullptr;
}
#undef EXPORT
}
