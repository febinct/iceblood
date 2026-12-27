// The extension receives one state pointer per input row, even though
// Iceblood dispatches a single group at a time. Every group owns its arena.
#include "aggregates.hpp"
#include "context.hpp"
#include "scalar.hpp"
#include "vectors.hpp"

#include <algorithm>
#include <new>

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

void register_aggregate(Module &m, Function &fn, const void *raw) {
    const auto declared = result_type(m, fn);
    if (at<Callbacks>(raw, 192).bind && (declared.id() < any_id || has_any(declared))) {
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
