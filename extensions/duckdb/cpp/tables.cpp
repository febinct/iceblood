#include "tables.hpp"
#include "opaque.hpp"
#include "planning.hpp"
#include "parser.hpp"
#include "profiling.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "duckpgq.hpp"
#include "config_services.hpp"
#include "registration.hpp"
#include "storage.hpp"
#include "operator.hpp"
#include "table_callbacks.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include "wire.hpp"
#include <optional>

namespace ibcpp {
namespace {
using tables::Behavior;
using tables::BindInput;
using tables::Bound;
using tables::InitInput;
using tables::Named;
using tables::Names;
using tables::Owned;
using tables::ScanInput;
using tables::State;
using tables::TableRef;
using tables::Types;
using tables::behavior_offset;

struct QueryRows {
    ib_query_result rows{};
    ~QueryRows() { if (rows.release) rows.release(rows.owner); }
};

// TableRef::ToString includes the replacement's own aliases. The outer
// table and column aliases still belong to the Iceblood binder. Keep the
// returned vectors in host format, including their original shape indexes.
struct Replacement : QueryRows {
    void bind(State *ref, bool execute) {
        switch (at<uint8_t>(ref, 8)) {
        case 1: case 2: case 3: case 5: case 6: case 9: // table, subquery, join, function, values, pivot
            break;
        default:
            throw std::runtime_error("unsupported C++ table reference");
        }
        name_table_arguments(ref);
        using Render = std::string (*)(const State *);
        auto from = at<Render>(at<void *>(ref), 2 * sizeof(void *))(ref);
        if (from.empty()) throw std::runtime_error("empty C++ table replacement");
        ipc::table_plan("select * from " + from, execute, rows);
    }

    void fetch(ib_call &call, uint64_t offset) const {
        call.count = std::min(call.count, rows.count - offset);
        if (!call.count) return;
        for (size_t i = 0; i < rows.schema.count; ++i) {
            const auto &src = rows.columns[i];
            auto &dst = call.out[i];
            if (dst.type != src.type) throw std::runtime_error("C++ table replacement type mismatch");
            const auto width = ipc::width(src.type);
            std::memcpy(dst.valid, src.valid + offset, call.count);
            // Variable-width payloads borrow the cursor's result through
            // serialization of every batch, even after an early LIMIT.
            std::memcpy(dst.data, static_cast<const char *>(src.data) + offset * width, call.count * width);
        }
    }
};

constexpr uint64_t root_index = 0;
constexpr uint8_t logical_get = 25;

// A bind_operator can return a scan whose bind data, implementation and
// schema have no counterpart in the function that the SQL binder selected.
// Keep the entire node until the last local and global states are gone.
struct PlannedScan {
    void *vptr;
    uint8_t kind;
    std::vector<Owned> children, expressions;
    Types resolved;
    uint64_t estimate;
    bool estimated;
    uint64_t table;
    Bound function;
    Owned bind;
    std::shared_ptr<void> info;
    Types returned;
    Names names;
    std::unordered_map<uint64_t, std::pair<std::string, LogicalType>> virtual_columns;
    std::vector<uint64_t> projection;
    std::map<uint64_t, Owned> filters;
    std::vector<Owned> multi_filters;
    std::vector<Value> parameters;
    Named named;
    uint8_t ordinality;
    Types inputs;
    Names input_names;
    std::vector<uint64_t> projected_inputs;
    std::string file_filters;
    std::optional<std::vector<Owned>> file_expressions;
    std::optional<uint64_t> total, filtered;
    Owned sample;
    bool pushed;
    Owned at_clause;
    std::shared_ptr<void> dynamic_filters;
    std::optional<uint64_t> ordinal;
    Owned row_groups;
    std::vector<uint64_t> partitions;
    std::vector<tables::ColumnIndex> columns;

    bool projects() const { return at<uint8_t>(&function.callbacks, 273); }

    void describe(Types &types, std::vector<uint64_t> &ids) const {
        if (table != root_index || !children.empty() || !expressions.empty() ||
            !filters.empty() || !multi_filters.empty() || dynamic_filters || ordinality || ordinal ||
            !inputs.empty() || !input_names.empty() || !projected_inputs.empty() ||
            sample || pushed || at_clause || row_groups || !partitions.empty() ||
            !file_filters.empty() || file_expressions)
            throw std::runtime_error("unsupported C++ scan modifiers");
        auto &b = function.callbacks;
        if (!b.scan || b.in_out || b.in_out_final)
            throw std::runtime_error("expected a bound C++ table scan");
        if (returned.empty() || returned.size() > 1024 || returned.size() != names.size() ||
            columns.size() > 1024 || projection.size() > 1024)
            throw std::runtime_error("invalid C++ scan schema");
        for (const auto &c : columns) {
            if (!c.has_index || c.index >= returned.size() || !c.field.empty() || c.type.id() ||
                c.full_read != 1 || !c.children.empty())
                throw std::runtime_error("unsupported C++ scan column");
            ids.push_back(c.index);
        }
        if (ids.empty()) {
            if (!virtual_columns.empty()) throw std::runtime_error("unsupported virtual C++ scan column");
            ids.push_back(0);
        }
        if (!projection.empty()) {
            std::vector<uint64_t> selected;
            for (auto i : projection) selected.push_back(ids.at(i));
            ids = std::move(selected);
        }
        for (auto id : ids) types.push_back(returned[id]);
        if (!resolved.empty() && resolved != types)
            throw std::runtime_error("inconsistent C++ scan result types");
    }
};
static_assert(sizeof(PlannedScan) == 1216);

// A bound operator has no general SQL rendering. Accept a projection of
// literal Values over the one-row dummy scan without converting them to SQL.
std::vector<Value> constant_projection(const State *op, size_t count) {
    using Nodes = std::vector<const void *>;
    if (at<uint8_t>(op, 8) != 1) throw std::runtime_error("unsupported C++ logical operator");
    const auto &children = at<Nodes>(op, 16);
    const auto &expressions = at<Nodes>(op, 40);
    if (children.size() != 1 || !children[0] || at<uint8_t>(children[0], 8) != 29 ||
        !at<Nodes>(children[0], 16).empty() || !at<Nodes>(children[0], 40).empty())
        throw std::runtime_error("unsupported C++ logical operator below projection");
    if (at<uint64_t>(op, 104) != root_index || !count || count > 1024 || expressions.size() != count)
        throw std::runtime_error("invalid C++ logical projection");
    std::vector<Value> values;
    for (auto *expr : expressions) {
        if (!expr || at<uint8_t>(expr, 8) != 75 || at<uint8_t>(expr, 9) != 31)
            throw std::runtime_error("unsupported C++ projection expression");
        const auto &value = at<Value>(expr, 72);
        if (!(at<LogicalType>(expr, 56) == value.type)) throw std::runtime_error("C++ projection type mismatch");
        values.push_back(value);
    }
    return values;
}

// The host binds this query against the statement snapshot and executes it
// only when opening the cursor. Shape ids are local to its result frame.
struct Relation : QueryRows {
    Module schema;
    uint64_t next = 0;

    void open(const ib_vector &column, bool execute, Types &types, Names &names) {
        if (column.type != IB_VARCHAR || !column.valid[0])
            throw std::runtime_error("expected a C++ TABLE subquery");
        const auto &sql = *static_cast<const ib_string *>(column.data);
        if (!sql.size || sql.size > (1u << 20)) throw std::runtime_error("C++ TABLE subquery must be 1 byte to 1 MiB");
        ipc::table_plan(std::string(sql.data, sql.size), execute, rows);
        const auto &s = rows.schema;
        if (s.type_count) schema.shapes.assign(s.types, s.types + s.type_count);
        for (size_t i = 0; i < s.count; ++i) {
            types.push_back(make_type(schema, s.columns[i].type));
            names.emplace_back(s.columns[i].name);
        }
    }

    std::unique_ptr<Chunk> read() {
        if (next == rows.count) return {};
        auto count = std::min<uint64_t>(2048, rows.count - next);
        auto batch = std::make_unique<Chunk>(schema, rows.columns, rows.schema.count, count, next);
        next += count;
        return batch;
    }
};

struct Cursor {
    std::shared_ptr<Context> context_owner;
    Context &context;
    std::shared_ptr<void> storage;
    Opaque opaque;
    Owned plan;
    std::vector<uint64_t> scan_ids, full_types;
    Bound bound;
    // A dispatcher can replace or clear the bound path. The host's scan
    // retains the registered name, including for expanded variadic calls.
    const std::string scan_name;
    // Output shape indexes belong to this bind, never to the catalog.
    Module output;
    Names names;
    Types results;
    std::vector<uint64_t> types;
    std::vector<ib_field> columns;
    std::deque<std::string> buffers;
    std::vector<Value> arguments;
    std::unique_ptr<Relation> relation;
    std::shared_ptr<void> filters;
    Owned bind, global;
    std::unique_ptr<Chunk> input;
    Owned local;
    std::unique_ptr<Chunk> chunk;
    Replacement replacement;
    std::unique_ptr<Cursor> delegated;
    uint64_t offset = 0;
    bool done = false, consumed = false;

    Cursor(const Function &fn, ib_call &call, bool execute, Opaque retained = {}, size_t depth = 0)
        : context_owner(is_storage_scan(fn) ? storage_context(fn, call) : std::make_shared<Context>(*fn.module)),
          context(*context_owner), opaque(std::move(retained)), bound(fn), scan_name(fn.name) {
        if (depth > 16) throw std::runtime_error("recursive opaque table replacement");
        std::vector<Value> projection;
        if (is_storage_scan(fn)) {
            auto s = bind_storage_scan(fn, call, context.client());
            auto delegated_scan = optimize_storage_marker(*fn.module, context.client(), s);
            storage = std::move(s.owner);
            names = std::move(s.names);
            if (delegated_scan) {
                plan.reset(static_cast<State *>(delegated_scan.release()));
                auto &scan = at<PlannedScan>(plan.get());
                scan.describe(results, scan_ids);
                if (results != s.types) throw std::runtime_error("native delegation changed the storage projection");
                for (size_t i = 0; i < scan_ids.size(); ++i)
                    if (scan_ids[i] != i) throw std::runtime_error("native delegation reordered storage columns");
                bound.callbacks = scan.function.callbacks;
            } else {
                bound.callbacks = at<Behavior>(s.function, behavior_offset);
                if (fn.desc.flags & IB_SCAN_FILTERS) bound.path.back() = at<std::string>(s.function, 8);
                bind.reset(static_cast<State *>(s.bind.release()));
                results = std::move(s.types);
            }
            if (!bound.callbacks.scan || bound.callbacks.in_out || bound.callbacks.in_out_final)
                throw std::runtime_error("unsupported storage table scan");
        } else {
            if ((execute || fn.name == "get_csr_w") && pgq_csr_function(fn))
                attach_pgq_csr(context, fn, call, execute);
            bind_function(fn, call, execute, projection, depth);
            if (delegated || replacement.rows.schema.count) return;
        }
        if (results.empty() || results.size() > 1024 || names.size() != results.size())
            throw std::runtime_error("invalid C++ table column count");
        for (size_t i = 0; i < results.size(); ++i) {
            if (names[i].empty() || names[i].size() >= 4096 || names[i].find('\0') != std::string::npos)
                throw std::runtime_error("invalid C++ table column name");
            types.push_back(read_type(output, &results[i]));
            columns.push_back(aliased_field(names[i], types.back(), results[i]));
        }
        if (plan && !at<PlannedScan>(plan.get()).projects()) {
            // The source fills every lane. Only selected columns need
            // wire type ids, and a column may be selected more than once.
            full_types.resize(at<PlannedScan>(plan.get()).returned.size());
            for (size_t i = 0; i < types.size(); ++i) full_types[scan_ids[i]] = types[i];
        }
        if (execute && !plan && bind && (fn.desc.flags & IB_SCAN_FILTERS)) {
            auto input = static_cast<const ib_scan_input *>(call.other);
            if (input->filters.size)
                filters = push_scan_filters(*fn.module, context.client(), bound, bind, results, names, input->filters);
        }
        if (execute && !projection.empty()) {
            chunk = std::make_unique<Chunk>(projection, &types);
            done = true;
        }
    }

    void keyword(Named &named, const std::string &name, Value value, const void *declared = nullptr) {
        if (!named.index.emplace(name, named.values.size()).second)
            throw std::runtime_error("duplicate C++ table argument " + name);
        bound.arguments.push_back(declared ? copy_type(declared) : value.type);
        bound.keywords.push_back(name);
        named.values.emplace_back(name, std::move(value));
    }

    void bind_function(const Function &fn, ib_call &call, bool execute, std::vector<Value> &projection, size_t depth) {
        Named named;
        Types inputs;
        Names input_names;
        const auto position = (fn.desc.flags & IB_TABLE_INPUT_MASK) >> IB_TABLE_INPUT_SHIFT;
        const auto present = opaque ? 0 : *static_cast<const uint64_t *>(call.other);
        for (size_t i = 0; i < fn.args.size(); ++i) {
            const auto *owned = opaque && opaque->inputs.at(i) ? &*opaque->inputs[i] : nullptr;
            const bool supplied = owned || (!opaque && ibcpp::supplied(call, present, i));
            if (!supplied && !fn.defaults.at(i)) {
                // Typed **kwargs reserve optional slots, but omitted options
                // do not appear in the call's named argument map.
                if (fn.option(i)) continue;
                throw std::runtime_error("missing required C++ table argument");
            }
            if (position == i + 1) {
                relation = std::make_unique<Relation>();
                relation->open(call.args[i], execute, inputs, input_names);
                // Only a typed NULL placeholder enters the argument list.
                // The extension receives the input as chunks, never as SQL.
                auto &value = arguments.emplace_back();
                value.type = copy_type(fn.declared[i]);
                bound.arguments.push_back(value.type);
                continue;
            }
            auto value = owned ? *owned : supplied
                ? make_table_value(argument_type(*fn.module, fn, i, call), call.args[i], buffers)
                : copy_value(fn.defaults[i]);
            if (!supplied && value.is_null && !ib_any_parameter(fn.args[i]))
                value.type = argument_type(*fn.module, fn, i);
            if (i < bound.positional) {
                // Fixed parameters retain the declaration (including ANY)
                // in GetArguments(). The Value carries the actual type. An
                // untyped *args instead specializes each repeated slot.
                auto declared = copy_type(fn.declared[i]);
                if ((fn.desc.flags & IB_VARIADIC) && declared.id() == any_id &&
                    at<uint8_t>(fn.declared[i], layout::parameter_kind - layout::parameter_type) == layout::varargs)
                    declared = value.type;
                bound.arguments.push_back(std::move(declared));
                arguments.push_back(std::move(value));
            } else if (i + 1 == fn.args.size() && fn.option(i) &&
                       std::strcmp(fn.table.base.names[i], "**kwargs") == 0) {
                if (value.is_null) throw std::runtime_error("invalid C++ table keyword arguments");
                const auto &fields = keyword_fields(value.type);
                const auto &values = value.children();
                if (fields.size() != values.size()) throw std::runtime_error("invalid C++ table keyword count");
                for (size_t j = 0; j < fields.size(); ++j) keyword(named, fields[j].first, values[j]);
            } else {
                // Every spelling of a typed option refers to the same
                // declaration. The package sees its canonical name once.
                const bool option = fn.option(i);
                const auto name = option
                    ? at<std::string>(static_cast<const char *>(fn.declared[i]) - layout::option_type).c_str()
                    : fn.table.base.names[i];
                keyword(named, name, std::move(value), option ? nullptr : fn.declared[i]);
            }
        }

        if (!relation && bound.callbacks.in_out) {
            for (const auto &value : arguments) inputs.push_back(value.type);
            input_names.resize(inputs.size());
        }
        TableRef ref;
        auto &source = opaque ? at<TableRef>(opaque->reference.get()) : ref;
        BindInput in{arguments, named, inputs, input_names, bound.callbacks.info.get(), nullptr, bound, source};
        auto &callbacks = bound.callbacks;
        if (callbacks.bind_operator) {
            auto op = callbacks.bind_operator(context.client(), in, root_index, names);
            if (op) {
                if (at<uint8_t>(op.get(), 8) == logical_get) {
                    auto &scan = at<PlannedScan>(op.get());
                    scan.describe(results, scan_ids);
                    callbacks = scan.function.callbacks;
                    plan = std::move(op);
                    return;
                }
                projection = constant_projection(op.get(), names.size());
                for (auto &value : projection) results.push_back(value.type);
            } else names.clear();
        }
        if (projection.empty() && callbacks.replace) {
            auto plan = callbacks.replace(context.client(), in);
            if (plan) {
                std::shared_ptr<void> owner(std::move(plan));
                if (auto nested = opaque_call(*fn.module, owner))
                    delegated = std::make_unique<Cursor>(*nested->function, call, execute, nested, depth + 1);
                else replacement.bind(static_cast<State *>(owner.get()), execute);
                return;
            }
        }
        if (projection.empty()) {
            if (!callbacks.bind) throw std::runtime_error("null C++ table replacement without bind callback");
            if (fn.name == "__semantic_view_create") {
                bind_catalog_metadata(fn, [&] { bind = callbacks.bind(context.client(), in, results, names); });
            } else bind = callbacks.bind(context.client(), in, results, names);
            check_scan(callbacks);
            if (relation && !callbacks.in_out)
                throw std::runtime_error("C++ TABLE parameter requires an input function");
        }
    }

    ib_table_schema schema() const {
        if (delegated) return delegated->schema();
        if (replacement.rows.schema.count) return replacement.rows.schema;
        return {columns.size(), columns.data(), output.shapes.size(), output.shapes.data()};
    }

    State *binding() const {
        return plan ? at<PlannedScan>(plan.get()).bind.get() : bind.get();
    }

    InitInput initialization() const {
        if (!plan) {
            InitInput in(binding(), columns.size());
            in.filters = filters.get();
            return in;
        }
        auto &scan = at<PlannedScan>(plan.get());
        InitInput in(binding(), scan.columns.empty() ? 1 : 0);
        for (auto &c : scan.columns) {
            in.ids.push_back(c.index);
            in.indexes.emplace_back(c.index);
        }
        if (scan.projects()) in.projection = scan.projection;
        return in;
    }

    void open() {
        if (delegated) return delegated->open();
        if (replacement.rows.schema.count || done) return;
        if (bound.callbacks.global) {
            auto in = initialization();
            global = bound.callbacks.global(context.client(), in);
        }
        // In-out functions called with constants receive the same one-row
        // input on every fetch. Copy values before releasing the init call.
        if (!relation && bound.callbacks.in_out) input = std::make_unique<Chunk>(arguments);
        arguments.clear();
        if (bound.callbacks.local) {
            auto in = initialization();
            local = bound.callbacks.local(context.execution(), in, global.get());
        }
    }

    void transform(ScanInput &in) {
        // Keep the old input alive until all slices of its output have
        // drained. HAVE_MORE_OUTPUT must see that exact same input again.
        if (consumed) input.reset();
        if (!input && relation) input = relation->read();
        if (input) {
            auto result = bound.callbacks.in_out(context.execution(), in, input->chunk(), chunk->chunk());
            if (result == 3) throw std::runtime_error("blocked C++ table inputs are unsupported");
            if (result > 3) throw std::runtime_error("invalid C++ table input result");
            consumed = result != 1;
            if (result == 2 && relation) relation->next = relation->rows.count;
            if (consumed && (!relation || relation->next == relation->rows.count))
                done = !bound.callbacks.in_out_final;
        } else if (auto flush = bound.callbacks.in_out_final) {
            // OperatorFinalizeResultType has its own ordering.
            const auto result = flush(context.execution(), in, chunk->chunk());
            if (result > 1) throw std::runtime_error("invalid C++ table finalization result");
            done = result == 1;
        } else done = true;
    }

    void finish_scan() {
        if (delegated) return delegated->finish_scan();
        if (done || bound.callbacks.in_out || replacement.rows.schema.count) return;
        done = true;
        profile_scan(context.client(), &bound.callbacks, binding(), local.get(), global.get(), scan_name);
    }

    void fetch(ib_call &call) {
        if (delegated) return delegated->fetch(call);
        if (replacement.rows.schema.count) {
            replacement.fetch(call, offset);
            offset += call.count;
            return;
        }
        size_t retries = 0;
        while (!chunk || offset == chunk->size()) {
            if (done) {
                call.count = 0;
                return;
            }
            chunk.reset();
            if (full_types.empty()) chunk = std::make_unique<Chunk>(output, types, 0, &results);
            else chunk = std::make_unique<Chunk>(output, full_types, 0, &at<PlannedScan>(plan.get()).returned);
            offset = 0;
            ScanInput in{binding(), local.get(), global.get()};
            if (bound.callbacks.in_out) transform(in);
            else bound.callbacks.scan(context.client(), in, chunk->chunk());
            const auto status = in.result.status;
            if (status == 4 || !in.result.tasks.empty() || in.mode)
                throw std::runtime_error("asynchronous C++ table scans are unsupported");
            const auto count = chunk->size();
            if (count > 2048 || !status || status > 3 || (status == 2 && !count) || (status == 3 && count))
                throw std::runtime_error("invalid C++ table scan result");
            if (!count && !bound.callbacks.in_out) finish_scan();
            // An operator can filter a whole input batch. Bound only empty
            // retries that don't consume input, never the number of batches.
            if (consumed && input) retries = 0;
            else if (!count && !done && ++retries > 2048)
                throw std::runtime_error("C++ table input made no progress");
        }
        // A LIMIT can reduce capacity below a single extension chunk.
        call.count = std::min(call.count, chunk->size() - offset);
        if (call.count) chunk->copy(call, call.count, 0, offset, full_types.empty() ? nullptr : &scan_ids);
        offset += call.count;
    }
};

template<bool open, bool ticket = false> int32_t start(ib_call *call) {
    return guarded(call, [&] {
        auto &source = *static_cast<Function *>(call->user);
        Opaque plan;
        if constexpr (ticket) plan = at<OpaqueScans>(source.data.get()).resolve(*call, open);
        const auto &fn = plan ? *plan->function : source;
        // Plan-only scans carry their bind data in a plan or a storage
        // catalog. They are visible in the function catalog, but cannot
        // infer an output schema or accept user-supplied bind data in SQL.
        if (plan_only(fn)) {
            auto name = fn.module->version == "v2.0.0" ? "\"" + fn.name + "\"" : fn.name;
            throw std::runtime_error("Cannot call function " + name + " directly - it has no bind function");
        }
        auto cursor = (fn.desc.flags & IB_VARIADIC)
            ? std::make_unique<Cursor>(expand_variadic(fn, call->argc), *call, open)
            : std::make_unique<Cursor>(fn, *call, open, plan);
        if (open) cursor->open();
        *reinterpret_cast<ib_table_schema *>(call->out) = cursor->schema();
        if (open) {
            *static_cast<Cursor **>(call->state) = cursor.release();
        } else {
            call->owner = cursor.release();
            call->release = [](void *p) { delete static_cast<Cursor *>(p); };
        }
    });
}

int32_t fetch(ib_call *call) {
    auto *cursor = *static_cast<Cursor **>(call->state);
    auto status = guarded(call, [&] { cursor->fetch(*call); });
    // The cursor outlives this call and the error buffer. Preserve the
    // failure for the state callbacks run after the scan objects are gone.
    if (!status) { cursor->done = true; cursor->context.fail(call->error); }
    return status;
}

int32_t close_cursor(ib_call *call) {
    std::unique_ptr<Cursor> cursor(std::exchange(*static_cast<Cursor **>(call->state), nullptr));
    // A LIMIT may close a cursor without requesting the terminal empty batch.
    if (cursor) return guarded(call, [&] { cursor->finish_scan(); });
    return 1;
}
}

void publish_opaque_scans(Module &m, const std::shared_ptr<OpaqueScans> &scans) {
    auto fn = std::make_unique<Function>();
    fn->module = &m;
    fn->data = scans;
    fn->name = scans->name = "__ib_statement_opaque_" + m.name;
    fn->args = {IB_VARCHAR};
    fn->table.base.positional = 1;
    fn->desc.kind = IB_TABLE;
    fn->desc.flags = IB_DYNAMIC_SCHEMA;
    fn->desc.state_size = sizeof(Cursor *);
    fn->desc.scalar = start<false, true>;
    fn->desc.init = start<true, true>;
    fn->desc.update = fetch;
    fn->desc.destroy = close_cursor;
    m.add(std::move(fn));
}

bool plan_only(const Function &fn) {
    if (is_storage_scan(fn)) return false;
    const auto &callbacks = at<Behavior>(fn.definition.get(), behavior_offset);
    return !callbacks.bind && !callbacks.replace && !callbacks.bind_operator;
}

void register_table(Module &m, Function &fn, const void *raw) {
    const auto &callbacks = at<Behavior>(raw, behavior_offset);
    // A dispatcher can select the entire bound function, including its
    // scan and initializers, from the arguments. Check those after bind.
    if (plan_only(fn)) check_scan(callbacks);
    fn.desc.kind = IB_TABLE;
    fn.desc.flags |= IB_DYNAMIC_SCHEMA | (fn.has_options() ? IB_TYPED_OPTIONS : 0);
    if ((m.name == "airport" && fn.name == "airport_take_flight") ||
        (m.name == "vgi" && (fn.name == "vgi_table_scan" || is_storage_scan(fn))))
        fn.desc.flags |= IB_SCAN_FILTERS;
    for (size_t i = 0; i < fn.declared.size(); ++i) {
        if (logical_id(fn.declared[i]) != 103) continue;
        if ((fn.desc.flags & IB_TABLE_INPUT_MASK) || i >= fn.table.base.positional ||
            i >= (IB_TABLE_INPUT_MASK >> IB_TABLE_INPUT_SHIFT) || fn.optional(i) ||
            ((fn.desc.flags & IB_VARIADIC) && i + 1 == fn.table.base.positional))
            throw std::runtime_error("expected one required positional C++ TABLE parameter");
        fn.desc.flags |= (i + 1) << IB_TABLE_INPUT_SHIFT;
    }
    fn.desc.result = 0;
    fn.desc.state_size = sizeof(Cursor *);
    fn.desc.scalar = start<false>;
    fn.desc.init = start<true>;
    fn.desc.update = fetch;
    fn.desc.destroy = close_cursor;
}
}
