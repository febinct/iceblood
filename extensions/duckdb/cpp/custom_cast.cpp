#include "casts.hpp"
#include "catalog.hpp"
#include "aliases.hpp"
#include "custom_cast.hpp"
#include "context.hpp"
#include "vectors.hpp"
#include <algorithm>

namespace ibcpp {
namespace {
using namespace cast_abi;

// MapCastInfo is a polymorphic object followed by four nested libstdc++
// unordered_maps: source id, source type, target id, target type. Read the
// intrusive list only, never the package's buckets, hash or equality functors.
// Both key layouts have an 8-byte aligned mapped value after the key.
template<class Visit> void entries(const void *map, Visit visit) {
    const auto *node = at<const void *>(map, 16);
    auto count = at<size_t>(map, 24);
    if (count > 65535) throw std::runtime_error("too many C++ cast registrations");
    for (size_t i = 0; i < count; ++i) {
        if (!node) throw std::runtime_error("truncated C++ cast registry");
        visit(static_cast<const char *>(node) + 8, static_cast<const char *>(node) + 16);
        node = at<const void *>(node);
    }
    if (node) throw std::runtime_error("invalid C++ cast registry");
}

struct Registration {
    // The registry keys may be alias-only declarations. Its provider
    // requires those exact keys, while the vectors require physical fields.
    LogicalType source, target;
    LogicalType input, output;
    void *set, *map;
    CastBinder bind;
    bool patch;
};

template<class Result> void execute(ib_call &call, Function &fn, const Registration &cast) {
    auto &module = *fn.module;
    const bool trying = fn.desc.kind == IB_TRY_CAST;
    Context context(module);
    Input bind{cast.set, cast.map, context.client()};
    // Calling the package's provider runs the registered binder or copies
    // BoundCastData using its virtual Copy. The registry owns the original.
    auto bound = reinterpret_cast<Bind<Result>>(cast.bind)(bind, cast.source, cast.target);
    if (!bound.function) throw std::runtime_error("registered C++ cast declined its signature");
    Local init{context.client(), bound.data.get()};
    Owned local;
    if (bound.init) local = bound.init(init);

    const std::vector<LogicalType> source{cast.input}, target{cast.output};
    for (uint64_t offset = 0; offset < call.count;) {
        auto n = std::min<uint64_t>(2048, call.count - offset);
        Chunk input(module, call.args, 1, n, offset, 0, &source);
        Chunk output(module, {fn.desc.result}, n, &target);
        std::string error;
        Parameters params{bound.data.get(), false, trying ? &error : nullptr, nullptr, nullptr,
                          local.get(), UINT64_MAX, false};
        bool ok = bound.function(input.vector(), output.vector(), n, params);
        if (!ok && !trying) throw std::runtime_error("C++ cast failed");
        // On TRY_CAST a false return means some lanes failed. Keep all
        // successful rows and the validity mask written by the callback.
        output.copy(call, n, offset);
        offset += n;
    }
}

int32_t invoke(ib_call *call) {
    return guarded(call, [&] {
        auto &fn = *static_cast<Function *>(call->user);
        auto &cast = *static_cast<const Registration *>(fn.definition.get());
        if (call->argc != 1 || !call->args || call->args[0].type != fn.args[0] ||
            !call->out || call->out->type != fn.desc.result)
            throw std::runtime_error("invalid C++ cast signature");
        if (cast.patch) execute<Current>(*call, fn, cast);
        else execute<Bound>(*call, fn, cast);
    });
}

LogicalType schema(Module &m, const LogicalType &type, const char *side) {
    if (type.id() != 100 || type.child_count()) return type;
    // Bare STRUCT is not the relaxed STRUCT(any ANY) matcher. Resolve
    // only the declared name, never infer fields from a different alias.
    if (!type.alias().empty() && !type.has_extension() && type.physical() == 24) {
        auto *known = registered_type(m, type.alias());
        if (known && known->id() == 100 && known->child_count() &&
            (known->alias().empty() || type_key(known->alias()) == type_key(type.alias()))) {
            auto result = *known;
            result.set_alias(type.alias());
            return result;
        }
    }
    auto name = type.alias().empty() ? "" : " " + type.alias();
    throw std::runtime_error(std::string("C++ cast ") + side + name + " has no STRUCT fields");
}

void publish_pair(Module &m, Registration cast, const void *node) {
    const size_t size = cast.patch ? sizeof(Current) : sizeof(Bound);
    const auto binder = at<CastBinder>(node, size);
    const auto cost = at<int64_t>(node, size + 8);
    if (!binder && !at<Cast>(node)) throw std::runtime_error("missing C++ cast callback");
    cast.input = schema(m, cast.source, "source");
    // A conversion from a named STRUCT to bare STRUCT removes the
    // alias and retains the exact field layout. Do not claim arbitrary
    // STRUCT-to-STRUCT conversions or guess a shape for another alias.
    if (cast.target.id() == 100 && cast.target.physical() == 24 && !cast.target.child_count() &&
        cast.target.alias().empty() && !cast.target.has_extension() &&
        cast.input.id() == 100 && !cast.input.alias().empty()) {
        cast.output = cast.input;
        cast.output.set_alias("");
    } else cast.output = schema(m, cast.target, "target");
    auto from = read_type(m, &cast.input);
    auto to = read_type(m, &cast.output);
    const auto source = encoded_alias(cast.source), target = encoded_alias(cast.target);
    // An erased child alias (or an unnamed logical type represented by
    // another storage tag) must never override casts on the storage type.
    if ((source.empty() && has_alias(cast.source)) ||
        (target.empty() && has_alias(cast.target)))
        throw std::runtime_error("C++ cast requires a distinct SQL type for its storage representation");
    if (from == IB_ANY || to == IB_ANY || !from || !to)
        throw std::runtime_error("a C++ cast needs concrete source and target types");
    auto name = "cast_" + source + "_" + target + "_" +
                std::to_string(cost < 0 ? 0 : uint64_t(cost) + 1);
    if (name.size() > 4095) throw std::runtime_error("C++ cast aliases exceed descriptor limit");
    auto definition = std::make_shared<Registration>(cast);
    for (auto kind : {IB_CAST, IB_TRY_CAST}) {
        auto fn = std::make_unique<Function>();
        fn->module = &m;
        fn->definition = definition;
        fn->name = name;
        fn->args = {from};
        fn->desc.kind = kind;
        fn->desc.result = to;
        // A custom binder can depend on the session or return a volatile cast.
        if (binder || (cast.patch && at<uint8_t>(node, sizeof(Bound)))) fn->desc.flags = IB_VOLATILE;
        fn->desc.scalar = invoke;
        m.add(std::move(fn));
    }
}
}

void publish_casts(Module &m, void *map, void *set, bool patch) {
    if (!map) return;
    CastBinder provider = nullptr;
    for (auto &p : static_cast<CastRegistry *>(set)->providers)
        if (p.info.get() == map) provider = p.bind;
    if (!provider) throw std::runtime_error("missing C++ cast registry owner");

    entries(static_cast<char *>(map) + 8, [&](auto sid, auto sources) {
        entries(sources, [&](auto src, auto targets) {
            auto source = copy_type(src);
            if (source.id() != at<uint8_t>(sid)) throw std::runtime_error("invalid C++ cast source");
            entries(targets, [&](auto tid, auto types) {
                entries(types, [&](auto dst, auto node) {
                    auto target = copy_type(dst);
                    if (target.id() != at<uint8_t>(tid)) throw std::runtime_error("invalid C++ cast target");
                    auto functions = m.functions.size(), shapes = m.shapes.size(), fields = m.fields.size();
                    try {
                        publish_pair(m, {source, target, {}, {}, set, map, provider, patch}, node);
                    } catch (const std::runtime_error &e) {
                        m.functions.resize(functions);
                        m.shapes.resize(shapes);
                        m.fields.resize(fields);
                        m.skip("cast " + std::to_string(source.id()) + " to " + std::to_string(target.id()), e.what());
                    }
                });
            });
        });
    });
}
}
