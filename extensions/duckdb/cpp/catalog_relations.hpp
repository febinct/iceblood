#pragma once
#include "catalog.hpp"
#include "types.hpp"
#include <unordered_set>

// Public DuckDB 2.0 catalog interfaces. CatalogEntry::Cast<T> checks the
// inheritance path before dispatching even a metadata-only virtual call.
// Use compiler-generated virtual tables for the objects handed to binders.
namespace duckdb {
struct CatalogEntry {
    uint64_t oid;
    uint8_t kind;
    void *set = nullptr;
    std::string name;
    bool deleted = false, temporary, internal = false;
    std::string extension;
    uint64_t timestamp = 0;
    ibcpp::Value comment;
    std::vector<std::pair<std::string, std::string>> tags;
    std::unordered_map<std::string, size_t> tag_indexes;
    void *child = nullptr, *parent = nullptr;

    CatalogEntry(uint64_t oid, uint8_t kind, const std::string &name, bool temporary)
        : oid(oid), kind(kind), name(name), temporary(temporary) {}
    virtual ~CatalogEntry() = default;
    using Owned = std::unique_ptr<void, ibcpp::Destroy>;
    struct Transaction { uint64_t fields[5]; };
    [[noreturn]] static void unavailable(const char *method) {
        throw std::runtime_error(std::string("unsupported Iceblood catalog operation: ") + method);
    }
    virtual Owned AlterEntry(void *, void *) { unavailable("AlterEntry"); }
    virtual Owned AlterEntry(Transaction, void *) { unavailable("AlterEntry"); }
    virtual void UndoAlter(void *, void *) { unavailable("UndoAlter"); }
    virtual void Rollback(void *) { unavailable("Rollback"); }
    virtual void OnDrop() { unavailable("OnDrop"); }
    virtual Owned Copy(void *) const { unavailable("Copy"); }
    virtual Owned GetInfo() const { unavailable("GetInfo"); }
    virtual void SetAsRoot() { unavailable("SetAsRoot"); }
    virtual std::string ToSQL() const { unavailable("ToSQL"); }
    virtual void *ParentCatalog() = 0;
    virtual const void *ParentCatalog() const = 0;
    virtual void *ParentSchema() = 0;
    virtual const void *ParentSchema() const = 0;
    virtual void Verify(void *) { unavailable("Verify"); }
};
struct InCatalogEntry : CatalogEntry {
    void *catalog;
    InCatalogEntry(uint64_t oid, uint8_t kind, const std::string &name, bool temporary, void *catalog)
        : CatalogEntry(oid, kind, name, temporary), catalog(catalog) {}
    void *ParentCatalog() override { return catalog; }
    const void *ParentCatalog() const override { return catalog; }
};
struct StandardEntry : InCatalogEntry {
    void *schema;
    std::unordered_set<std::string> dependencies;
    StandardEntry(uint64_t oid, uint8_t kind, const std::string &name, bool temporary, void *catalog, void *schema)
        : InCatalogEntry(oid, kind, name, temporary, catalog), schema(schema) {}
    void *ParentSchema() override { return schema; }
    const void *ParentSchema() const override { return schema; }
};
static_assert(sizeof(CatalogEntry) == 256 && sizeof(InCatalogEntry) == 264 && sizeof(StandardEntry) == 328);

struct TableCatalogEntry : StandardEntry {
    using StandardEntry::StandardEntry;
    std::vector<Owned> constraints;
    virtual bool HasGeneratedColumns() const { unavailable("HasGeneratedColumns"); }
    virtual bool ColumnExists(const std::string &) const = 0;
    virtual const void *GetColumn(const std::string &) const = 0;
    virtual const void *GetColumn(uint64_t) const = 0;
    virtual std::vector<ibcpp::LogicalType> GetTypes() const = 0;
    virtual const void *GetColumns() const = 0;
    virtual void *GetStorage() { throw std::runtime_error("Iceblood tables have no native DuckDB storage"); }
    virtual Owned GetStatistics(void *, uint64_t) { unavailable("GetStatistics"); }
    virtual Owned GetSample() { unavailable("GetSample"); }
    virtual uint64_t GetColumnIndex(std::string &, bool) const = 0;
    // The package's private binder expects a DuckDB TableFunction and
    // FunctionData. It cannot execute a host scan using that pair.
    virtual Owned GetScanFunction(void *, Owned &) { unavailable("TableCatalogEntry::GetScanFunction"); }
    virtual Owned GetScanFunction(void *, Owned &, const void *) { unavailable("TableCatalogEntry::GetScanFunction"); }
    virtual bool IsDuckTable() const { return false; }
    virtual void *TryGetDuckTableEntry() { return nullptr; }
    virtual std::vector<uint64_t> GetColumnSegmentInfo(const void *, const void *) { unavailable("GetColumnSegmentInfo"); }
    virtual void InitializeColumnSegmentInfoScan(void *) { unavailable("InitializeColumnSegmentInfoScan"); }
    virtual bool ScanColumnSegmentInfo(const void *, void *, void *) { unavailable("ScanColumnSegmentInfo"); }
    virtual Owned GetStorageInfo(void *) { unavailable("GetStorageInfo"); }
    virtual void BindUpdateConstraints(void *, void *, void *, void *, void *) { unavailable("BindUpdateConstraints"); }
    virtual ibcpp::LogicalType GetExpectedTypeForInsert(const void *) const { unavailable("GetExpectedTypeForInsert"); }
    virtual Owned GetDefaultExpressionForColumn(void *, const void *, const void *, ib_wide, const void *) const {
        unavailable("GetDefaultExpressionForColumn");
    }
    virtual Owned GetVirtualColumns() const { unavailable("GetVirtualColumns"); }
    virtual std::vector<uint64_t> GetRowIdColumns() const { unavailable("GetRowIdColumns"); }
    virtual void *CreateTrigger(Transaction, void *) { unavailable("CreateTrigger"); }
    virtual void ScanTriggers(Transaction, const void *) const { unavailable("ScanTriggers"); }
    virtual void *GetTrigger(Transaction, const std::string &) const { unavailable("GetTrigger"); }
    virtual bool DropTrigger(Transaction, const std::string &, bool) { unavailable("DropTrigger"); }
};
static_assert(sizeof(TableCatalogEntry) == 352);

struct ViewCatalogEntry : StandardEntry {
    using StandardEntry::StandardEntry;
    struct Info {
        std::vector<ibcpp::LogicalType> types;
        std::vector<std::string> names;
    };
    void *query = nullptr;
    std::string sql;
    std::vector<std::string> aliases;
    uint8_t security = 0;
    mutable std::mutex lock;
    mutable std::shared_ptr<Info> data;
    mutable int state = 2;
    uint64_t thread = 0;
    ibcpp::Names<ibcpp::Value> comments;

    virtual std::shared_ptr<Info> GetColumnInfo() const = 0;
    virtual void BindView(void *, int) { unavailable("BindView"); }
    virtual void UpdateBinding(const void *, const void *) { unavailable("UpdateBinding"); }
    virtual const void *GetQuery() { unavailable("ViewCatalogEntry::GetQuery"); }
};
static_assert(sizeof(ViewCatalogEntry) == 536);
}
