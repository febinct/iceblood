#include "catalog_relations.hpp"
#include "connection.hpp"
#include "constants.hpp"
#include "context.hpp"
#include "expression_node.hpp"
#include "vectors.hpp"

namespace ibcpp {
namespace {
using duckdb::FunctionData;
using duckdb::TableFunction;
using duckdb::TableCatalogEntry;
using Expressions = TableFunction::Expressions;
using Node = expression_node::Node;

struct Binding final : FunctionData {
    std::shared_ptr<void> attachment;
    std::shared_ptr<TableCatalogEntry> entry;
    std::string database, schema, identity, source;
    tables::Names columns, predicates;
    tables::Types types;

    std::unique_ptr<FunctionData> Copy() const override { return std::make_unique<Binding>(*this); }
    bool Equals(const FunctionData &other) const override {
        auto *rhs = dynamic_cast<const Binding *>(&other);
        return rhs && entry == rhs->entry && identity == rhs->identity && predicates == rhs->predicates;
    }
    bool SupportStatementCache() const override { return false; }
};

TableCatalogEntry *table_entry(const FunctionData *data) {
    auto *bound = dynamic_cast<const Binding *>(data);
    if (!bound) throw std::runtime_error("invalid Iceblood table scan binding");
    return bound->entry.get();
}

// Resolve physical columns through the get's binding. Expression aliases
// may come from a CTE and are never used as SQL identifiers.
struct Filter {
    const Binding &bound;
    uint64_t table;
    const std::vector<tables::ColumnIndex> &indexes;

    std::string column(const void *expr) const {
        if (!expr) return {};
        auto &node = at<Node>(expr);
        if (node.kind != 28 || node.type != 228 || at<uint64_t>(expr, 88) || at<uint64_t>(expr, 72) != table)
            return {};
        auto slot = at<uint64_t>(expr, 80);
        if (slot >= indexes.size()) return {};
        auto &id = indexes[slot];
        if (!id.has_index || id.full_read != 1 || !id.children.empty() || id.index >= bound.columns.size() ||
            !(bound.types[id.index] == node.result)) return {};
        return bound.columns[id.index];
    }

    std::string predicate(const void *expr) const {
        if (!expr) return {};
        auto &node = at<Node>(expr);
        if (node.result.id() != 10) return {};
        if (node.kind == 34 && (node.type == 14 || node.type == 15)) {
            auto &args = at<Expressions>(expr, sizeof(Node));
            if (args.size() != 1) return {};
            auto name = column(args[0].get());
            if (name.empty()) return {};
            return name + (node.type == 14 ? " is null" : " is not null");
        }
        // 2.0 comparisons are bound scalar functions. Leave casts, other
        // expressions and collated or extension-defined types above the scan.
        if (node.kind != 33 || node.type < 25 || node.type > 30 || at<void *>(expr, 496)) return {};
        auto &args = at<Expressions>(expr, 472);
        if (args.size() != 2) return {};
        auto name = column(args[0].get());
        auto *value = constant_value(args[1].get());
        if (name.empty() || !value || value->is_null || !(value->type == expression_type(args[0].get())) ||
            !value->type.alias().empty() || value->type.has_extension()) return {};
        auto id = value->type.id();
        // VARCHAR can hide a host collation absent from LogicalType.
        if (id < 10 || id > 15) return {};
        constexpr const char *ops[] = {" = ", " <> ", " < ", " > ", " <= ", " >= "};
        return name + ops[node.type - 25] + render_literal(*value);
    }
};

void pushdown(void *, const void *get, FunctionData *data, Expressions &filters) {
    auto *bound = dynamic_cast<Binding *>(data);
    if (!bound || !get || at<uint8_t>(get, 8) != 25 || at<void *>(get, 600) != data)
        throw std::runtime_error("invalid Iceblood scan filter binding");
    Filter filter{*bound, at<uint64_t>(get, 104), at<std::vector<tables::ColumnIndex>>(get, 1192)};
    for (auto it = filters.begin(); it != filters.end();) {
        auto sql = filter.predicate(it->get());
        if (sql.empty()) ++it;
        else {
            bound->predicates.push_back(std::move(sql));
            it = filters.erase(it);
        }
    }
}

struct Cursor final : tables::State {
    virtual uint64_t MaxThreads() const { return 1; }
    const Binding *bind;
    Query rows;
    uint64_t offset = 0;
    Cursor(const Binding *bind, const std::string &sql) : bind(bind), rows(sql, true) {}
};

tables::Owned open_scan(void *, tables::InitInput &input) {
    auto *bound = dynamic_cast<const Binding *>(input.bind);
    if (!bound || input.ids.empty() || input.ids.size() != input.indexes.size() || input.filters ||
        input.sample || input.multi_file)
        throw std::runtime_error("unsupported Iceblood scan input");
    for (size_t i = 0; i < input.ids.size(); ++i) {
        auto &column = input.indexes[i];
        if (!column.has_index || column.index != input.ids[i] || column.index >= bound->columns.size() ||
            column.full_read != 1 || !column.field.empty() || !column.children.empty() || column.type.id())
            throw std::runtime_error("unsupported Iceblood scan column");
    }

    std::string sql = "select ";
    tables::Types types;
    tables::Names names;
    auto project = [&](uint64_t pos) {
        if (pos >= input.ids.size()) throw std::runtime_error("invalid Iceblood scan projection");
        auto id = input.ids[pos];
        // Distinct labels preserve repeated projections through host SQL.
        if (!types.empty()) sql += ", ";
        names.push_back("c" + std::to_string(types.size()));
        sql += bound->columns[id] + " as " + names.back();
        types.push_back(bound->types[id]);
    };
    if (input.projection.empty()) {
        for (size_t i = 0; i < input.ids.size(); ++i) project(i);
    } else {
        for (auto pos : input.projection) project(pos);
    }
    sql += " from " + bound->source;
    for (size_t i = 0; i < bound->predicates.size(); ++i)
        sql += (i ? " and " : " where ") + bound->predicates[i];

    if (bound->identity != relation_identity(bound->database, bound->schema, bound->entry->name))
        throw std::runtime_error("Iceblood table changed since scan bind");
    auto cursor = std::make_unique<Cursor>(bound, sql);
    if (cursor->rows.types != types || cursor->rows.names != names)
        throw std::runtime_error("Iceblood scan schema changed since bind");
    return tables::Owned(cursor.release());
}

void scan(void *, tables::ScanInput &input, void *output) {
    auto *cursor = dynamic_cast<Cursor *>(input.global);
    if (!cursor || cursor->bind != input.bind || !output)
        throw std::runtime_error("invalid Iceblood table scan cursor");
    auto &rows = cursor->rows;
    auto n = std::min<uint64_t>(2048, rows.count() - cursor->offset);
    Chunk batch(Module{}, rows.data().columns, rows.types.size(), n, cursor->offset, 0, &rows.types);
    batch.move_to(output);
    cursor->offset += n;
}
}

TableFunction bind_catalog_scan(std::shared_ptr<TableCatalogEntry> entry, std::shared_ptr<void> owner,
                                std::string database, std::string schema, std::string identity,
                                std::string source, tables::Names names, std::unique_ptr<FunctionData> &bind) {
    auto data = std::make_unique<Binding>();
    data->types = entry->GetTypes();
    if (names.empty() || data->types.size() != names.size())
        throw std::runtime_error("invalid Iceblood scan schema");
    data->attachment = std::move(owner);
    data->entry = std::move(entry);
    data->database = std::move(database);
    data->schema = std::move(schema);
    data->identity = std::move(identity);
    data->source = std::move(source);
    data->columns = std::move(names);
    TableFunction fn;
    fn.get_table_entry = table_entry;
    fn.init_global = open_scan;
    fn.function = scan;
    fn.pushdown_complex_filter = pushdown;
    bind = std::move(data);
    return fn;
}
}
