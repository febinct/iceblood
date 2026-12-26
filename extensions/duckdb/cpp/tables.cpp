#include "tables.hpp"
#include "context.hpp"
#include "registration.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include "wire.hpp"

#include <algorithm>
#include <unordered_map>

namespace ibcpp {
namespace {
// The table ABI passes a unique_ptr to each state by value. Its first
// virtual entries are the complete and deleting destructors.
struct State;
using Owned = std::unique_ptr<State, Destroy>;
static_assert(sizeof(Owned) == sizeof(void *));
using Types = std::vector<LogicalType>;
using Names = std::vector<std::string>;
struct BindInput;
struct InitInput;
struct ScanInput;
using Bind = Owned (*)(void *, BindInput &, Types &, Names &);
using Replace = Owned (*)(void *, BindInput &);
using BindOperator = Owned (*)(void *, BindInput &, uint64_t, Names &);
using Global = Owned (*)(void *, InitInput &);
using Local = Owned (*)(void *, InitInput &, State *);
using Scan = void (*)(void *, ScanInput &, void *);
using InOut = uint8_t (*)(void *, ScanInput &, void *, void *);

// The polymorphic SimpleFunction base precedes the callbacks in the
// declaration. The non-polymorphic bound object starts at the callbacks.
constexpr size_t behavior_offset = 176;
struct Behavior {
    Bind bind;
    Replace replace;
    BindOperator bind_operator;
    Global global;
    Local local;
    Scan scan;
    InOut in_out;
    void *in_out_final;
    unsigned char optional_callbacks_and_flags[224];
    std::shared_ptr<void> info;
    unsigned char scheduling[16];
};
static_assert(sizeof(Behavior) == 320 && offsetof(Behavior, info) == 288);

void check_scan(const Behavior &b) {
    if (b.in_out_final)
        throw std::runtime_error("C++ table input finalization is unsupported");
    if (!b.bind || (!b.scan && !b.in_out))
        throw std::runtime_error("missing C++ table bind or scan callback");
}

struct Bound {
    Behavior callbacks;
    Names path;
    std::string empty, extra;
    Types arguments;
    uint64_t positional;
    Names keywords;
    LogicalType result;
    std::shared_ptr<const void> definition;

    explicit Bound(const Function &fn)
        : callbacks(at<Behavior>(fn.definition.get(), behavior_offset)),
          path{"system", "main", fn.name}, extra(at<std::string>(fn.definition.get(), 40)),
          positional(fn.table.base.positional), definition(fn.definition) {}
};
static_assert(sizeof(Bound) == 488 && offsetof(Bound, definition) == 472);

// An extension can use find(), contains() or at(), as well as iterating
// the named arguments. Its libstdc++ index uses the cached, case-folded
// Jenkins one-at-a-time hash, so the functor must not be noexcept.
unsigned char fold(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

struct Hash {
    size_t operator()(const std::string &name) const {
        uint32_t h = 0;
        for (unsigned char c : name) {
            h = (h + fold(c)) * 1025u;
            h ^= h >> 6;
        }
        h *= 9u;
        return (h ^ (h >> 11)) * 32769u;
    }
};
struct Equal {
    bool operator()(const std::string &a, const std::string &b) const {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                          [](char x, char y) { return fold(x) == fold(y); });
    }
};
struct Named {
    std::vector<std::pair<std::string, Value>> values;
    std::unordered_map<std::string, uint64_t, Hash, Equal> index;
};
static_assert(sizeof(Named) == 80);

// A plain table call has no input plan, sample, alias or ordinality.
struct TableRef {
    virtual ~TableRef() = default;
    virtual std::string render() const { throw std::runtime_error("unsupported table SQL rendering"); }
    virtual bool equals(const TableRef &) const { throw std::runtime_error("unsupported table reference comparison"); }
    virtual Owned copy() { throw std::runtime_error("unsupported table reference copy"); }
    virtual void serialize(void *) const { throw std::runtime_error("unsupported table serialization"); }

    uint8_t kind = 5;
    std::string alias;
    void *sample = nullptr;
    uint32_t offset = UINT32_MAX, length = 0;
    std::shared_ptr<void> dependency;
    Names aliases;
    void *expression = nullptr;
    std::shared_ptr<void> info;
    void *subquery = nullptr;
    uint8_t ordinality = 0;
};
struct BindInput {
    std::vector<Value> &args;
    Named &named;
    Types &input_types;
    Names &input_names;
    void *info;
    void *binder;
    Bound &function;
    TableRef &ref;
    void *plan = nullptr, *multi_file = nullptr;
};
static_assert(sizeof(BindInput) == 80 && sizeof(TableRef) == 144);

struct ColumnIndex {
    bool has_index = true;
    uint64_t index;
    std::string field;
    LogicalType type;
    uint8_t full_read = 1;
    std::vector<ColumnIndex> children;
    explicit ColumnIndex(uint64_t i) : index(i) {}
};
struct InitInput {
    State *bind;
    std::vector<uint64_t> ids;
    std::vector<ColumnIndex> indexes;
    std::vector<uint64_t> projection;
    void *filters = nullptr, *sample = nullptr, *op = nullptr, *multi_file = nullptr;
    InitInput(State *state, size_t count) : bind(state) {
        for (size_t i = 0; i < count; ++i) {
            ids.push_back(i);
            indexes.emplace_back(i);
        }
    }
};
static_assert(sizeof(ColumnIndex) == 88 && sizeof(InitInput) == 112);

struct AsyncResult {
    uint8_t status = 1; // implicit: an empty chunk ends the scan
    std::vector<Owned> tasks;
    uint8_t pool = 0;
};
struct ScanInput {
    State *bind, *local, *global;
    AsyncResult result{};
    uint8_t mode = 0; // synchronous
    void *interrupt = nullptr;
};
static_assert(sizeof(ScanInput) == 80 && offsetof(ScanInput, mode) == 64);

// TableRef::ToString includes the replacement's own aliases. The outer
// table and column aliases still belong to the Iceblood binder. Keep the
// returned vectors in host format, including their original shape indexes.
struct Replacement {
    ib_query_result rows{};
    ~Replacement() { if (rows.release) rows.release(rows.owner); }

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

struct Cursor {
    Context context;
    Bound bound;
    // Output shape indexes belong to this bind, never to the catalog.
    Module output;
    Names names;
    Types results;
    std::vector<uint64_t> types;
    std::vector<ib_field> columns;
    std::vector<Value> arguments;
    Owned bind, global;
    std::unique_ptr<Chunk> input;
    Owned local;
    std::unique_ptr<Chunk> chunk;
    Replacement replacement;
    uint64_t offset = 0;
    bool done = false;

    Cursor(const Function &fn, ib_call &call, bool execute) : context(*fn.module), bound(fn) {
        Named named;
        const auto present = *static_cast<const uint64_t *>(call.other);
        for (size_t i = 0; i < fn.args.size(); ++i) {
            const bool supplied = (present >> i) & 1;
            if (!supplied && !fn.defaults.at(i)) {
                // Typed **kwargs reserve optional slots, but omitted options
                // do not appear in the call's named argument map.
                if ((fn.table.options >> i) & 1) continue;
                throw std::runtime_error("missing required C++ table argument");
            }
            auto value = supplied ? make_value(argument_type(*fn.module, fn, i, call), call.args[i])
                                  : copy_value(fn.defaults[i]);
            if (!supplied && value.is_null && fn.args[i] != IB_ANY)
                value.type = argument_type(*fn.module, fn, i);
            bound.arguments.push_back(value.type);
            if (i < bound.positional) {
                arguments.push_back(std::move(value));
            } else {
                // Every spelling of a typed option refers to the same
                // declaration. The package sees its canonical name once.
                const auto name = (fn.table.options >> i) & 1
                    ? at<std::string>(static_cast<const char *>(fn.declared[i]) - layout::option_type).c_str()
                    : fn.table.base.names[i];
                if (!named.index.emplace(name, named.values.size()).second)
                    throw std::runtime_error(std::string("duplicate C++ table argument ") + name);
                bound.keywords.emplace_back(name);
                named.values.emplace_back(name, std::move(value));
            }
        }

        Types inputs;
        Names input_names;
        if (bound.callbacks.in_out) {
            for (const auto &value : arguments) inputs.push_back(value.type);
            input_names.resize(inputs.size());
        }
        TableRef ref;
        BindInput in{arguments, named, inputs, input_names, bound.callbacks.info.get(), nullptr, bound, ref};
        auto &callbacks = bound.callbacks;
        std::vector<Value> projection;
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
            check_scan(callbacks); // bind can replace the scan or its initializers
        }
        if (results.empty() || results.size() > 1024 || names.size() != results.size())
            throw std::runtime_error("invalid C++ table column count");
        for (size_t i = 0; i < results.size(); ++i) {
            if (names[i].empty() || names[i].size() >= 4096 || names[i].find('\0') != std::string::npos)
                throw std::runtime_error("invalid C++ table column name");
            types.push_back(read_type(output, &results[i]));
            columns.push_back({names[i].c_str(), types.back()});
        }
        if (execute && !projection.empty()) {
            chunk = std::make_unique<Chunk>(projection, &types);
            done = true;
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
        if (bound.callbacks.in_out) input = std::make_unique<Chunk>(arguments);
        arguments.clear();
        if (bound.callbacks.local) {
            InitInput in(bind.get(), columns.size());
            local = bound.callbacks.local(context.execution(), in, global.get());
        }
    }

    void fetch(ib_call &call) {
        if (replacement.rows.schema.count) {
            replacement.fetch(call, offset);
            offset += call.count;
            return;
        }
        if (!chunk || offset == chunk->size()) {
            if (done) {
                call.count = 0;
                return;
            }
            chunk.reset();
            chunk = std::make_unique<Chunk>(output, types, 0, &results);
            offset = 0;
            ScanInput in{bind.get(), local.get(), global.get()};
            if (bound.callbacks.scan) {
                bound.callbacks.scan(context.client(), in, chunk->chunk());
            } else {
                const auto result = bound.callbacks.in_out(context.execution(), in, input->chunk(), chunk->chunk());
                if (result == 3) throw std::runtime_error("blocked C++ table inputs are unsupported");
                if (result > 3) throw std::runtime_error("invalid C++ table input result");
                // NEED_MORE_INPUT and FINISHED can accompany a last batch.
                // Drain it, but never replay the only row after it was consumed.
                done = result != 1;
            }
            const auto status = in.result.status;
            if (status == 4 || !in.result.tasks.empty() || in.mode)
                throw std::runtime_error("asynchronous C++ table scans are unsupported");
            const auto count = chunk->size();
            if (count > 2048 || !status || status > 3 || (status == 2 && !count) || (status == 3 && count))
                throw std::runtime_error("invalid C++ table scan result");
            if (!count) done = true;
        }
        // A LIMIT can reduce capacity below a single extension chunk.
        call.count = std::min(call.count, chunk->size() - offset);
        if (call.count) chunk->copy(call, call.count, 0, offset);
        offset += call.count;
    }
};

template<bool open> int32_t start(ib_call *call) {
    return guarded(call, [&] {
        auto cursor = std::make_unique<Cursor>(*static_cast<Function *>(call->user), *call, open);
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
    if (!status) cursor->context.fail(call->error);
    return status;
}

int32_t close_cursor(ib_call *call) {
    delete std::exchange(*static_cast<Cursor **>(call->state), nullptr);
    return 1;
}
}

void register_table(Module &, Function &fn, const void *raw) {
    const auto &callbacks = at<Behavior>(raw, behavior_offset);
    if (!callbacks.replace && !callbacks.bind_operator) check_scan(callbacks);
    fn.desc.kind = IB_TABLE;
    fn.desc.flags = IB_DYNAMIC_SCHEMA | (fn.table.options ? IB_TYPED_OPTIONS : 0);
    fn.desc.result = 0;
    fn.desc.state_size = sizeof(Cursor *);
    fn.desc.scalar = start<false>;
    fn.desc.init = start<true>;
    fn.desc.update = fetch;
    fn.desc.destroy = close_cursor;
}
}
