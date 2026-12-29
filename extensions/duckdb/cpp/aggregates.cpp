// The extension receives one state pointer per input row, even though
// Iceblood dispatches a single group at a time. Every group owns its arena.
#include "aggregates.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "scalar.hpp"
#include "vectors.hpp"

#include <algorithm>
#include <cmath>
#include <new>
#include <type_traits>

namespace ibcpp {
namespace {

// An extension can allocate through either ArenaAllocator or its Allocator
// wrapper. Both paths append to the same block chain, released with the group.
struct Block {
    Allocator *owner;
    uint8_t *data;
    uint64_t bytes, used, capacity;
    Block *next, *prev;
};

struct Arena {
    struct Private {
        virtual ~Private() = default;
        int free_type = 1; // DOES_NOT_REQUIRE_FREE
        void *debug = nullptr;
        Arena *arena;
        explicit Private(Arena *a) : arena(a) {}
    };
    Allocator *heap = allocator();
    uint64_t initial = 2048;
    Block *head = nullptr, *tail = nullptr;
    Allocator wrapper{allocate, release, resize, &context};
    uint64_t allocated = 0;
    Private context{this};

    ~Arena() {
        while (head) {
            auto *block = head;
            head = block->next;
            block->owner->free(block->owner->private_data, block->data, block->bytes);
            delete block;
        }
    }

    static uint8_t *allocate(void *ctx, uint64_t size) {
        auto &a = *static_cast<Private *>(ctx)->arena;
        auto *block = a.head;
        if (size > PTRDIFF_MAX) throw std::bad_alloc();
        const auto start = block ? (block->used + 7) & ~uint64_t(7) : 0;
        if (block && start <= block->capacity && size <= block->capacity - start) {
            block->used = start + size;
            return block->data + start;
        }
        auto capacity = std::max(a.initial, size);
        auto next = std::make_unique<Block>(Block{a.heap, nullptr, capacity, size, capacity, block, nullptr});
        next->data = a.heap->allocate(a.heap->private_data, capacity);
        if (!next->data) throw std::bad_alloc();
        if (block) block->prev = next.get();
        else a.tail = next.get();
        a.head = next.release();
        a.allocated += capacity;
        return a.head->data;
    }
    static void release(void *, uint8_t *, uint64_t) {}
    static uint8_t *resize(void *ctx, uint8_t *ptr, uint64_t old_size, uint64_t size) {
        auto *result = allocate(ctx, size);
        if (ptr) std::memcpy(result, ptr, std::min(old_size, size));
        return result;
    }
};
static_assert(sizeof(Block) == 56 && sizeof(Allocator) == 32);

using Owned = std::unique_ptr<void, Destroy>;
struct Bound;
struct BindInput {
    void *client;
    BoundSimple *simple;
    std::vector<void *> *arguments;
    void *names;
    Bound *bound;
};

struct StateInput {
    const Bound *function;
    void *data;
};
struct Input {
    StateInput state;
    Arena *arena;
    uint8_t combine_mode = 1; // PRESERVE_INPUT
    void *clustered = nullptr;
    void *multiplicities = nullptr;
};
struct FinalizeInput {
    Input input;
    void *local = nullptr;
    Owned owned;
};
static_assert(sizeof(StateInput) == 16 && sizeof(Input) == 48 && sizeof(FinalizeInput) == 64);

struct Callbacks {
    uint64_t (*size)(StateInput *);
    void (*init)(StateInput *, void **, uint64_t);
    void (*update)(void *, Input *, uint64_t, void *, uint64_t);
    void (*combine)(void *, void *, Input *, uint64_t);
    void (*finalize)(void *, FinalizeInput *, void *, uint64_t, uint64_t);
    Owned (*init_local)(const Bound *, void *);
    void *cluster_and_window[4];
    Owned (*bind)(BindInput *);
    void *unbind;
    void (*destroy)(void *, Input *, uint64_t);
    void *statistics_and_serialization[4];
    void *rewrite;
    uint8_t policy;
    uint8_t rest[39];
};
static_assert(sizeof(Callbacks) == 184 && offsetof(Callbacks, destroy) == 96);

struct Properties {
    uint8_t stability, nulls, errors, collation, aliases, names, ordered;
    uint8_t aggregate_properties[4];
};

struct Bound {
    Properties properties;
    Callbacks callbacks;
    std::shared_ptr<void> info;
    BoundSignature signature;

    Bound(const Function &fn, const void *raw, const ib_call &call)
        : info(at<std::shared_ptr<void>>(raw, 376)), signature(fn, call) {
        auto *bytes = static_cast<const uint8_t *>(raw);
        std::memcpy(&properties, bytes + layout::properties, sizeof(properties));
        std::memcpy(&callbacks, bytes + 192, sizeof(callbacks));
    }
};
static_assert(sizeof(Bound) == 416);

// Packages can copy an engine aggregate, change its name and register
// that copy as their own. Keep the operation in the callback, independent
// of both the owner and the name the new definition receives.
struct Declaration {
    struct Parameter {
        std::string name;
        LogicalType type;
        std::shared_ptr<const void> default_value;
        uint8_t kind = layout::standard;
        bool named = true;
    };
    virtual ~Declaration() = default;
    std::string name, extra;
    std::vector<std::string> path;
    std::string empty;
    std::vector<Parameter> parameters;
    std::shared_ptr<void> options;
    LogicalType result;
    Properties properties{};
    Callbacks callbacks{};
    std::shared_ptr<void> info;
};
static_assert(sizeof(Declaration) == 392 && sizeof(Declaration::Parameter) == layout::parameter_size);

template<class T> T lane(const Value &v) {
    T x;
    static_assert(sizeof(x) <= sizeof(v.data));
    std::memcpy(&x, &v.data, sizeof(x));
    return x;
}
template<class T> int compare(T a, T b) {
    if constexpr (std::is_floating_point_v<T>) {
        // NaNs compare equal to one another and after all numbers.
        if (std::isnan(a) || std::isnan(b)) return int(std::isnan(a)) - int(std::isnan(b));
    }
    return int(a > b) - int(a < b);
}
__int128 duration(const Value &v) {
    struct Interval { int32_t months, days; int64_t micros; };
    auto x = lane<Interval>(v);
    return (__int128(x.months) * 30 + x.days) * 86400000000LL + x.micros;
}
// The packed TIMETZ offset is biased and reversed. Compare UTC micros
// first and retain the encoded offset as a tiebreaker.
auto time_key(uint64_t bits) {
    auto zone = bits & 0xffffff;
    return std::make_pair((bits >> 24) + zone * 1000000, zone);
}
int bit_order(const std::string &a, const std::string &b) {
    auto padding = [](const std::string &bits) -> size_t {
        if (bits.size() < 2 || uint8_t(bits[0]) > 7) throw std::runtime_error("invalid BIT value");
        return uint8_t(bits[0]);
    };
    auto x = padding(a), y = padding(b);
    auto n = 8 * (a.size() - 1) - x, m = 8 * (b.size() - 1) - y;
    for (size_t i = 0; i < std::min(n, m); ++i, ++x, ++y) {
        bool l = a[1 + x / 8] & (128 >> (x % 8));
        bool r = b[1 + y / 8] & (128 >> (y % 8));
        if (l != r) return l ? 1 : -1;
    }
    return compare(n, m);
}
bool collated(const LogicalType &type) {
    if (type.id() == timetz_id || type.id() == bit_id) return true;
    if (type.physical() == 23 || type.physical() == 29) return collated(type.child());
    for (size_t i = 0; i < type.child_count(); ++i)
        if (collated(type.child(i))) return true;
    return false;
}
int compare_values(const Value &a, const Value &b) {
    // Top-level NULLs are ignored. A NULL child sorts last within a key.
    if (a.is_null || b.is_null) return int(a.is_null) - int(b.is_null);
    if (a.type.id() == timetz_id) return compare(time_key(a.data.lo), time_key(b.data.lo));
    if (a.type.id() == bit_id) return bit_order(a.bytes(), b.bytes());
    switch (a.type.physical()) {
    case 1: case 2: case 4: case 6: case 8: return compare(a.data.lo, b.data.lo);
    case 3: return compare(lane<int8_t>(a), lane<int8_t>(b));
    case 5: return compare(lane<int16_t>(a), lane<int16_t>(b));
    case 7: return compare(lane<int32_t>(a), lane<int32_t>(b));
    case 9: return compare(lane<int64_t>(a), lane<int64_t>(b));
    case 11: return compare(lane<float>(a), lane<float>(b));
    case 12: return compare(lane<double>(a), lane<double>(b));
    case 21: return compare(duration(a), duration(b));
    case 23: case 24: case 29: {
        const auto &l = a.children(), &r = b.children();
        for (size_t i = 0; i < std::min(l.size(), r.size()); ++i)
            if (int order = compare_values(l[i], r[i])) return order;
        return compare(l.size(), r.size());
    }
    case 200: return a.bytes().compare(b.bytes());
    case 203: return compare(lane<unsigned __int128>(a), lane<unsigned __int128>(b));
    case 204: return compare(lane<__int128>(a), lane<__int128>(b));
    default: throw std::runtime_error("unsupported C++ min/max comparison");
    }
}

template<class T> T &aggregate_state(void *states, uint64_t i) {
    // Only Chunk(Module &, void *, count) supplies these internal
    // pointers. POINTER is never a SQL argument or result.
    auto state = vector_value(states, i);
    if (state.type.id() != 51 || state.is_null || !state.data.lo)
        throw std::runtime_error("invalid C++ aggregate state vector");
    return *lane<T *>(state);
}

// Package binders retain ANY and bare DECIMAL in the declaration until
// the aggregate bind callback. The logical arguments already describe
// the bound expressions, including decimal width and scale.
BoundSimple &resolve_first_argument(BindInput *input) {
    auto &sig = *input->simple;
    if (has_any(sig.args.at(0))) sig.args[0] = input->bound->signature.logical_args.at(0);
    return sig;
}

enum class Selection { minimum, maximum, any_value };
template<Selection mode> struct Selected {
    // Heap root is the least preferred retained value. Ordinary min/max
    // and any_value use a single slot.
    std::vector<Value> values;
    size_t limit = 1;

    static Selected &group(void *states, uint64_t i) { return aggregate_state<Selected>(states, i); }
    static bool better(const Value &a, const Value &b) {
        if (mode == Selection::any_value) return false;
        auto order = compare_values(a, b);
        return mode == Selection::minimum ? order < 0 : order > 0;
    }
    void insert(Value v) {
        if (values.size() == limit) {
            if (!better(v, values.front())) return;
            std::pop_heap(values.begin(), values.end(), better);
            values.pop_back();
        }
        values.push_back(std::move(v));
        std::push_heap(values.begin(), values.end(), better);
    }
    static Owned bind(BindInput *in) {
        auto &sig = resolve_first_argument(in);
        // DuckDB 2.0 resolves collated extrema by the bound name, using
        // arg_min for "min" and arg_max for every other name, even aliases.
        if (mode != Selection::any_value && collated(sig.args.at(0))) {
            if (type_key(sig.path.back()) == "min") Selected<Selection::minimum>::install(in->bound->callbacks);
            else Selected<Selection::maximum>::install(in->bound->callbacks);
        }
        if (sig.args.size() == 1) sig.result = sig.args[0];
        else {
            Module schema;
            auto child = read_type(schema, &sig.args.at(0));
            sig.result = make_type(schema, schema.shape(IB_LIST, {{"", child}}));
        }
        return {};
    }
    static void update(void *args, Input *, uint64_t argc, void *states, uint64_t n) {
        for (uint64_t i = 0; i < n; ++i) {
            auto &g = group(states, i);
            if (mode == Selection::any_value && !g.values.empty()) continue;
            auto v = vector_value(args, i);
            if (v.is_null) continue;
            // The first non-NULL input determines N for this group.
            if (g.values.empty() && argc == 2) {
                auto count = vector_value(static_cast<char *>(args) + 24, i);
                if (count.is_null) throw std::runtime_error("Invalid input for MIN/MAX: n value cannot be NULL");
                auto k = lane<int64_t>(count);
                if (k <= 0) throw std::runtime_error("Invalid input for MIN/MAX: n value must be > 0");
                if (k >= 1000000) throw std::runtime_error("Invalid input for MIN/MAX: n value must be < 1000000");
                g.limit = size_t(k);
            }
            g.insert(std::move(v));
        }
    }
    static void combine(void *src, void *dst, Input *, uint64_t n) {
        for (uint64_t i = 0; i < n; ++i) {
            auto &a = group(dst, i);
            const auto &b = group(src, i);
            if (a.values.empty()) a.limit = b.limit;
            for (const auto &v : b.values) a.insert(v);
        }
    }
    static void finalize(void *states, FinalizeInput *in, void *out, uint64_t n, uint64_t offset) {
        const auto &sig = in->input.state.function->signature.simple;
        for (uint64_t i = 0; i < n; ++i) {
            const auto &values = group(states, i).values;
            Value result{sig.result};
            if (!values.empty()) {
                if (sig.args.size() == 1) result = values.front();
                else {
                    auto sorted = values;
                    std::sort_heap(sorted.begin(), sorted.end(), better);
                    result.set_children(std::move(sorted));
                }
            }
            set_vector_value(out, offset + i, result);
        }
    }
    static void install(Callbacks &cb) {
        cb.size = [](StateInput *) -> uint64_t { return sizeof(Selected); };
        cb.init = [](StateInput *, void **states, uint64_t n) {
            for (uint64_t i = 0; i < n; ++i) new (states[i]) Selected();
        };
        cb.bind = bind;
        cb.update = update;
        cb.combine = combine;
        cb.finalize = finalize;
        cb.destroy = [](void *states, Input *, uint64_t n) {
            for (uint64_t i = 0; i < n; ++i) group(states, i).~Selected();
        };
    }
};

// Semantic model builders resolve aggregate calls and bind their result
// types in the package. Other packages can copy the very same overloads.
template<class T, bool count = false> struct Total {
    T value = 0;
    bool present = count;
    void add(T x) {
        if constexpr (std::is_floating_point_v<T>) value += x;
        else if (__builtin_add_overflow(value, x, &value)) throw std::overflow_error("aggregate overflow");
        present = true;
    }
    static T number(const Value &v) {
        if constexpr (count) return 1;
        if constexpr (std::is_floating_point_v<T>) return lane<double>(v);
        switch (v.type.physical()) {
        case 1: return lane<uint8_t>(v);
        case 5: return lane<int16_t>(v);
        case 7: return lane<int32_t>(v);
        case 9: return lane<int64_t>(v);
        case 204: return lane<__int128>(v);
        default: throw std::runtime_error("unsupported SUM argument type");
        }
    }
    static Total &group(void *states, uint64_t i) { return aggregate_state<Total>(states, i); }
    static void install(Callbacks &cb) {
        cb.size = [](StateInput *) -> uint64_t { return sizeof(Total); };
        cb.init = [](StateInput *, void **states, uint64_t n) {
            for (uint64_t i = 0; i < n; ++i) new (states[i]) Total();
        };
        cb.update = [](void *args, Input *, uint64_t argc, void *states, uint64_t n) {
            for (uint64_t i = 0; i < n; ++i) {
                if (count && !argc) group(states, i).add(1);
                else {
                    auto v = vector_value(args, i);
                    if (!v.is_null) group(states, i).add(number(v));
                }
            }
        };
        cb.combine = [](void *src, void *dst, Input *, uint64_t n) {
            for (uint64_t i = 0; i < n; ++i) {
                const auto &other = group(src, i);
                if (other.present) group(dst, i).add(other.value);
            }
        };
        cb.finalize = [](void *states, FinalizeInput *in, void *out, uint64_t n, uint64_t offset) {
            for (uint64_t i = 0; i < n; ++i) {
                const auto &g = group(states, i);
                Value result{in->input.state.function->signature.simple.result, !g.present};
                std::memcpy(&result.data, &g.value, sizeof(T));
                set_vector_value(out, offset + i, result);
            }
        };
    }
};

struct Aggregate {
    Arguments arguments;
    Bound bound;
    std::unique_ptr<Expression> expression;
    Owned data;
    std::vector<uint64_t> tags;
    uint64_t literals = 0;

    Aggregate(Module &m, Function &source, const void *raw, const ib_call &call = {})
        : arguments(source, call),
          bound(arguments.mapped ? *arguments.mapped : source, raw, arguments.binding(call)) {
        auto &fn = arguments.mapped ? *arguments.mapped : source;
        if (call.other) literals = at<uint64_t>(call.other);
        if (call.args) {
            for (size_t i = 0; i < call.argc; ++i) tags.push_back(call.args[i].type);
        } else if (!arguments.mapped) tags = source.args;
        // An aggregate retains its expression, never the host's input buffers.
        arguments.vectors.clear();
        bound.signature.specialize(arguments);
        auto &cb = bound.callbacks;
        if (cb.bind) {
            // A fixed bind can survive until unload. An ANY bind can survive
            // several guarded updates. Neither owns the executing query.
            expression = std::make_unique<Expression>(m, fn, arguments.binding(call), Context::Role::bind);
            arguments.label(*expression, source, call);
            auto &children = expression->children();
            BindInput input{expression->client(), &bound.signature.simple, &children, &arguments.names, &bound};
            data = cb.bind(&input);
            if (fn.desc.flags & IB_RESOLVE_SCALAR) {
                auto &sig = bound.signature;
                if (has_any(sig.simple.result) || sig.simple.result.id() == 0 || sig.simple.result.id() == 2)
                    throw std::runtime_error("aggregate bind left its result type unresolved");
                sig.logical_result = sig.simple.result;
            }
            if (!expression->arguments_unchanged() || !bound.signature.unchanged(fn))
                throw std::runtime_error("aggregate bind changed its signature or arguments");
        }
        auto &declared = at<Properties>(raw, layout::properties);
        if (bound.properties.aliases != declared.aliases || bound.properties.names != declared.names ||
            bound.properties.ordered != declared.ordered || bound.properties.stability != declared.stability ||
            bound.properties.nulls > 1)
            throw std::runtime_error("invalid aggregate properties after bind");
        if (cb.rewrite && cb.policy == 0)
            throw std::runtime_error("aggregate requires a logical plan rewrite");
        if (!cb.size || !cb.init || !cb.update || !cb.combine || !cb.finalize)
            throw std::runtime_error("missing required aggregate callback");
    }
    StateInput state() const { return {&bound, data.get()}; }
    size_t size() const {
        auto input = state();
        auto n = bound.callbacks.size(&input);
        if (!n || n > PTRDIFF_MAX) throw std::runtime_error("invalid aggregate state size");
        return n;
    }
};

// Keep the one-element vector ready for destroy even after an allocation
// failure in update or finalize. A fixed signature stores its payload inline.
// ANY resolves at group initialization, even for groups with no update calls.
struct alignas(16) Group {
    std::shared_ptr<Aggregate> agg;
    std::vector<std::max_align_t> dynamic;
    Arena arena;
    Chunk single;
    Group(Function &fn, const ib_call &call)
        : agg(fn.data ? std::static_pointer_cast<Aggregate>(fn.data)
                      : std::make_shared<Aggregate>(*fn.module, fn, fn.definition.get(), call)),
          dynamic(fn.data ? 0 : 1 + (agg->size() - 1) / sizeof(std::max_align_t)),
          single(*fn.module, payload(), 1) {}
    void *payload() { return dynamic.empty() ? static_cast<void *>(this + 1) : dynamic.data(); }
};

int32_t describe(ib_call *call) {
    return guarded(call, [&] {
        auto &fn = at<Function>(call->user);
        Aggregate agg(*fn.module, fn, fn.definition.get(), *call);
        describe_result(*call, agg.bound.signature.logical_result);
    });
}

int32_t init(ib_call *call) {
    return guarded(call, [&] {
        auto &fn = at<Function>(call->user);
        if (!fn.data && !(fn.desc.flags & IB_VARIADIC) && call->argc != fn.args.size())
            throw std::runtime_error("missing C++ aggregate input types");
        auto *group = new (call->state) Group(fn, *call);
        auto &agg = *group->agg;
        auto input = agg.state();
        void *state = group->payload();
        try {
            agg.bound.callbacks.init(&input, &state, 1);
        } catch (...) {
            group->~Group();
            throw;
        }
    });
}

int32_t update(ib_call *call) {
    return guarded(call, [&] {
        auto &group = at<Group>(call->state);
        auto &agg = *group.agg;
        auto &fn = at<Function>(call->user);
        auto &m = *fn.module;
        if (call->argc != agg.tags.size()) throw std::runtime_error("C++ aggregate argument count changed");
        // Update has no constant mask in other. Reuse the validated
        // bind mask when specializing a STRING_LITERAL parameter.
        ib_call_with_arguments frame{};
        if ((fn.desc.flags & IB_PARAMETERS) && std::find(fn.args.begin(), fn.args.end(), IB_STRING_LITERAL) != fn.args.end()) {
            frame.base.base = reinterpret_cast<const ib_call_with_types &>(*call);
            if (call->argc > 64) frame.tail = reinterpret_cast<const ib_call_with_arguments &>(*call).tail;
            frame.base.base.base.other = &agg.literals;
        }
        Arguments arguments(fn, frame.base.base.base.other ? frame.base.base.base : *call);
        if (arguments.present != agg.arguments.present || arguments.present_tail != agg.arguments.present_tail ||
            arguments.names != agg.arguments.names ||
            arguments.types != agg.arguments.types)
            throw std::runtime_error("C++ aggregate parameters changed");
        for (size_t i = 0; i < call->argc; ++i) {
            if (call->args[i].type != agg.tags[i] ||
                (!arguments.mapped && ib_any_parameter(fn.args[i]) && agg.tags[i] >= IB_NESTED(0) &&
                 !(argument_type(m, fn, i, *call) == agg.bound.signature.logical_args[i])))
                throw std::runtime_error("C++ aggregate input type changed");
        }
        Input input{agg.state(), &group.arena};
        for (uint64_t offset = 0; offset < call->count;) {
            auto count = std::min<uint64_t>(2048, call->count - offset);
            auto &types = agg.bound.signature.logical_args;
            auto args = arguments.chunk(m, *call, types, count, offset);
            Chunk states(m, group.payload(), count);
            agg.bound.callbacks.update(args->vectors(), &input, types.size(), states.vector(), count);
            offset += count;
        }
    });
}

int32_t combine(ib_call *call) {
    return guarded(call, [&] {
        auto &group = at<Group>(call->state);
        auto &agg = *group.agg;
        auto &other = *const_cast<Group *>(static_cast<const Group *>(call->other));
        if (other.agg->tags != agg.tags || other.agg->arguments.present != agg.arguments.present ||
            other.agg->arguments.present_tail != agg.arguments.present_tail ||
            other.agg->arguments.names != agg.arguments.names ||
            other.agg->bound.signature.logical_args != agg.bound.signature.logical_args ||
            !(other.agg->bound.signature.logical_result == agg.bound.signature.logical_result))
            throw std::runtime_error("C++ aggregate input type changed");
        Input input{agg.state(), &group.arena};
        agg.bound.callbacks.combine(other.single.vector(), group.single.vector(), &input, 1);
    });
}

int32_t finalize(ib_call *call) {
    return guarded(call, [&] {
        auto &fn = at<Function>(call->user);
        auto &group = at<Group>(call->state);
        auto &agg = *group.agg;
        auto &cb = agg.bound.callbacks;
        FinalizeInput input{{agg.state(), &group.arena}, nullptr, nullptr};
        if (cb.init_local) {
            input.owned = cb.init_local(&agg.bound, agg.data.get());
            input.local = input.owned.get();
        }
        const std::vector<LogicalType> results{agg.bound.signature.logical_result};
        if (fn.desc.flags & IB_RESOLVE_SCALAR) verify_result(*fn.module, *call, results.front());
        auto tag = fn.desc.flags & IB_RESOLVE_SCALAR ? call->out->type : fn.desc.result;
        Chunk output(*fn.module, std::vector<uint64_t>{tag}, 1, &results);
        cb.finalize(group.single.vector(), &input, output.vector(), 1, 0);
        output.copy(*call, 1);
    });
}

int32_t destroy(ib_call *call) {
    auto &group = at<Group>(call->state);
    auto status = guarded(call, [&] {
        auto &agg = *group.agg;
        Input input{agg.state(), &group.arena};
        if (auto callback = agg.bound.callbacks.destroy)
            callback(group.single.vector(), &input, 1);
    });
    group.~Group();
    return status;
}
} // namespace

std::vector<std::shared_ptr<const void>> aggregate_definitions(const std::string &name) {
    Module schema;
    std::vector<std::shared_ptr<const void>> result;
    auto any = make_type(schema, IB_ANY);
    if (name == "sum") {
        for (auto input : {IB_ANY_DECIMAL, IB_BOOL, IB_SMALLINT, IB_INTEGER, IB_BIGINT, IB_HUGEINT, IB_DOUBLE}) {
            auto fn = std::make_shared<Declaration>();
            fn->name = name;
            fn->path = {"system", "main", name};
            auto arg = input == IB_ANY_DECIMAL ? unbound_decimal_type() : make_type(schema, input);
            fn->parameters.push_back({"arg", arg, {}});
            if (input == IB_DOUBLE) {
                fn->result = arg;
                Total<double>::install(fn->callbacks);
            } else {
                Total<__int128>::install(fn->callbacks);
                fn->result = make_type(schema, IB_HUGEINT);
                if (input == IB_ANY_DECIMAL) {
                    fn->result = arg;
                    fn->callbacks.bind = [](BindInput *in) -> Owned {
                        Module schema;
                        auto &sig = resolve_first_argument(in);
                        auto type = read_type(schema, &sig.args.at(0));
                        if (type >> 16 != 1) throw std::runtime_error("expected DECIMAL for SUM");
                        sig.result = make_type(schema, IB_DECIMAL(38, type & 255));
                        return {};
                    };
                }
            }
            result.push_back(std::move(fn));
        }
        return result;
    }
    if (name == "count" || name == "count_star") {
        for (bool unary : {true, false}) {
            if (unary && name == "count_star") continue;
            auto fn = std::make_shared<Declaration>();
            fn->name = name;
            fn->path = {"system", "main", name};
            if (unary) fn->parameters.push_back({"arg", any, {}});
            fn->result = make_type(schema, IB_BIGINT);
            fn->properties.nulls = 1;
            Total<int64_t, true>::install(fn->callbacks);
            result.push_back(std::move(fn));
        }
        return result;
    }
    for (bool second : {false, true}) {
        auto fn = std::make_shared<Declaration>();
        fn->name = name;
        fn->path = {"system", "main", name};
        auto arg = name == "any_value" && !second ? unbound_decimal_type() : any;
        fn->parameters.push_back({"arg", arg, {}});
        fn->result = arg;
        if (name == "any_value") {
            Selected<Selection::any_value>::install(fn->callbacks);
        } else {
            if (name == "min") Selected<Selection::minimum>::install(fn->callbacks);
            else if (name == "max") Selected<Selection::maximum>::install(fn->callbacks);
            else throw std::runtime_error("unknown C++ engine aggregate");
            if (second) {
                fn->parameters.push_back({"n", make_type(schema, IB_BIGINT), {}});
                fn->result = make_type(schema, schema.shape(IB_LIST, {{"", IB_ANY}}));
            }
        }
        result.push_back(std::move(fn));
    }
    return result;
}

void register_aggregate(Module &m, Function &fn, const void *raw) {
    const auto declared = result_type(m, fn);
    if (has_template(declared) || (at<Callbacks>(raw, 192).bind && (declared.id() < any_id || has_any(declared)))) {
        fn.desc.result = IB_ANY;
        fn.desc.flags |= IB_RESOLVE_SCALAR;
        fn.desc.scalar = describe;
    } else {
        fn.desc.result = read_type(m, &declared);
    }
    fn.desc.state_size = sizeof(Group);
    if ((fn.desc.flags & IB_EXPRESSION_NAMES) || std::find(fn.args.begin(), fn.args.end(), IB_STRING_LITERAL) != fn.args.end() ||
        ((!fn.args.empty() || (fn.desc.flags & (IB_VOLATILE | IB_STATEMENT_STABLE))) && at<Callbacks>(raw, 192).bind))
        fn.desc.flags |= IB_CONSTANT_ARGUMENTS;
    if (!(fn.desc.flags & (IB_PARAMETERS | IB_CONSTANT_ARGUMENTS | IB_RESOLVE_SCALAR)) &&
        std::none_of(fn.args.begin(), fn.args.end(), ib_any_parameter)) {
        auto agg = std::make_shared<Aggregate>(m, fn, raw);
        auto size = agg->size();
        if (size > PTRDIFF_MAX - sizeof(Group)) throw std::runtime_error("invalid aggregate state size");
        fn.desc.state_size += size;
        fn.data = std::move(agg);
    }
    // The aggregate executor decides which NULL rows to skip after FILTER.
    fn.desc.flags |= IB_CALLED_ON_NULL;
    fn.desc.init = init;
    fn.desc.update = update;
    fn.desc.combine = combine;
    fn.desc.finalize = finalize;
    fn.desc.destroy = destroy;
}
}
