#include "tables.hpp"
#include "profiling.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "registration.hpp"
#include "storage.hpp"
#include "table_callbacks.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include "wire.hpp"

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
    void bind(const State *ref, bool execute) {
        switch (at<uint8_t>(ref, 8)) {
        case 1: case 2: case 3: case 5: case 6: case 9: // table, subquery, join, function, values, pivot
            break;
        default:
            throw std::runtime_error("unsupported C++ table reference");
        }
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

// A bound operator has no general SQL rendering. Accept a projection of
// literal Values over the one-row dummy scan without converting them to SQL.
constexpr uint64_t root_index = 0;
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
    Owned bind, global;
    std::unique_ptr<Chunk> input;
    Owned local;
    std::unique_ptr<Chunk> chunk;
    Replacement replacement;
    uint64_t offset = 0;
    bool done = false, consumed = false;

    Cursor(const Function &fn, ib_call &call, bool execute)
        : context_owner(is_storage_scan(fn) ? storage_context(fn, call) : std::make_shared<Context>(*fn.module)),
          context(*context_owner), bound(fn), scan_name(fn.name) {
        std::vector<Value> projection;
        if (is_storage_scan(fn)) {
            auto s = bind_storage_scan(fn, call, context.client());
            storage = std::move(s.owner);
            bound.callbacks = at<Behavior>(s.function, behavior_offset);
            bind.reset(static_cast<State *>(s.bind.release()));
            names = std::move(s.names);
            results = std::move(s.types);
            if (!bound.callbacks.scan || bound.callbacks.in_out || bound.callbacks.in_out_final)
                throw std::runtime_error("unsupported storage table scan");
        } else {
            bind_function(fn, call, execute, projection);
            if (replacement.rows.schema.count) return;
        }
        if (results.empty() || results.size() > 1024 || names.size() != results.size())
            throw std::runtime_error("invalid C++ table column count");
        for (size_t i = 0; i < results.size(); ++i) {
            if (names[i].empty() || names[i].size() >= 4096 || names[i].find('\0') != std::string::npos)
                throw std::runtime_error("invalid C++ table column name");
            types.push_back(read_type(output, &results[i]));
            columns.push_back(aliased_field(names[i], types.back(), results[i]));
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

    void bind_function(const Function &fn, ib_call &call, bool execute, std::vector<Value> &projection) {
        Named named;
        Types inputs;
        Names input_names;
        const auto position = (fn.desc.flags & IB_TABLE_INPUT_MASK) >> IB_TABLE_INPUT_SHIFT;
        const auto present = *static_cast<const uint64_t *>(call.other);
        for (size_t i = 0; i < fn.args.size(); ++i) {
            const bool supplied = ibcpp::supplied(call, present, i);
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
            auto value = supplied ? make_table_value(argument_type(*fn.module, fn, i, call), call.args[i], buffers)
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
        BindInput in{arguments, named, inputs, input_names, bound.callbacks.info.get(), nullptr, bound, ref};
        auto &callbacks = bound.callbacks;
        if (callbacks.bind_operator) {
            auto op = callbacks.bind_operator(context.client(), in, root_index, names);
            if (op) {
                projection = constant_projection(op.get(), names.size());
                for (auto &value : projection) results.push_back(value.type);
            } else names.clear();
        }
        if (projection.empty() && callbacks.replace) {
            auto plan = callbacks.replace(context.client(), in);
            if (plan) {
                replacement.bind(plan.get(), execute);
                return;
            }
        }
        if (projection.empty()) {
            if (!callbacks.bind) throw std::runtime_error("null C++ table replacement without bind callback");
            bind = callbacks.bind(context.client(), in, results, names);
            check_scan(callbacks);
            if (relation && !callbacks.in_out)
                throw std::runtime_error("C++ TABLE parameter requires an input function");
        }
    }

    ib_table_schema schema() const {
        if (replacement.rows.schema.count) return replacement.rows.schema;
        return {columns.size(), columns.data(), output.shapes.size(), output.shapes.data()};
    }

    void open() {
        if (replacement.rows.schema.count || done) return;
        if (bound.callbacks.global) {
            InitInput in(bind.get(), columns.size());
            global = bound.callbacks.global(context.client(), in);
        }
        // In-out functions called with constants receive the same one-row
        // input on every fetch. Copy values before releasing the init call.
        if (!relation && bound.callbacks.in_out) input = std::make_unique<Chunk>(arguments);
        arguments.clear();
        if (bound.callbacks.local) {
            InitInput in(bind.get(), columns.size());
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
        if (done || bound.callbacks.in_out || replacement.rows.schema.count) return;
        done = true;
        profile_scan(context.client(), &bound.callbacks, bind.get(), local.get(), global.get(), scan_name);
    }

    void fetch(ib_call &call) {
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
            chunk = std::make_unique<Chunk>(output, types, 0, &results);
            offset = 0;
            ScanInput in{bind.get(), local.get(), global.get()};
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
        if (call.count) chunk->copy(call, call.count, 0, offset);
        offset += call.count;
    }
};

template<bool open> int32_t start(ib_call *call) {
    return guarded(call, [&] {
        const auto &fn = *static_cast<Function *>(call->user);
        // Plan-only scans carry their bind data in a plan or a storage
        // catalog. They are visible in the function catalog, but cannot
        // infer an output schema or accept user-supplied bind data in SQL.
        if (plan_only(fn)) {
            auto name = fn.module->version == "v2.0.0" ? "\"" + fn.name + "\"" : fn.name;
            throw std::runtime_error("Cannot call function " + name + " directly - it has no bind function");
        }
        auto cursor = (fn.desc.flags & IB_VARIADIC)
            ? std::make_unique<Cursor>(expand_variadic(fn, call->argc), *call, open)
            : std::make_unique<Cursor>(fn, *call, open);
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

bool plan_only(const Function &fn) {
    if (is_storage_scan(fn)) return false;
    const auto &callbacks = at<Behavior>(fn.definition.get(), behavior_offset);
    return !callbacks.bind && !callbacks.replace && !callbacks.bind_operator;
}

void register_table(Module &, Function &fn, const void *raw) {
    const auto &callbacks = at<Behavior>(raw, behavior_offset);
    // A dispatcher can select the entire bound function, including its
    // scan and initializers, from the arguments. Check those after bind.
    if (plan_only(fn)) check_scan(callbacks);
    fn.desc.kind = IB_TABLE;
    fn.desc.flags |= IB_DYNAMIC_SCHEMA | (fn.has_options() ? IB_TYPED_OPTIONS : 0);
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
