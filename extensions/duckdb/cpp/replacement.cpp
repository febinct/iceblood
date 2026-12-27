#include "replacement.hpp"
#include "config_services.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "opaque.hpp"
#include <string_view>

namespace ibcpp {
namespace {
constexpr size_t max_bytes = 1 << 20;
using Path = std::vector<std::string>;

// QualifiedName stores the full path followed by the empty Identifier
// referenced when the input omits its catalog or schema.
struct Input {
    Path path;
    std::string empty;
    const std::string &catalog, &schema, &table;

    explicit Input(Path parts)
        : path(std::move(parts)), catalog(path.size() >= 3 ? path.front() : empty),
          schema(path.size() >= 2 ? path[path.size() - 2] : empty), table(path.back()) {}
};
static_assert(sizeof(Input) == 80);

Path components(ib_string name) {
    if (!name.data || !name.size || name.size > max_bytes)
        throw std::runtime_error("invalid C++ replacement scan name");
    std::string_view rest(name.data, name.size);
    Path parts;
    for (;;) {
        auto separator = rest.find('\0');
        if (!separator || rest.empty()) throw std::runtime_error("empty C++ replacement scan identifier");
        parts.emplace_back(rest.substr(0, separator));
        if (separator == rest.npos) return parts;
        rest.remove_prefix(separator + 1);
    }
}

struct TableRef;
using Owned = std::unique_ptr<TableRef, Destroy>;
struct Scan {
    Owned (*replace)(void *, Input &, void *);
    void *data; // owned by the package's shared ReplacementScan
};
static_assert(sizeof(Scan) == 16);

struct DatabaseScans {
    const ReplacementScans &scans;
    std::mutex &lock;
    ReplacementScans snapshot() const {
        std::lock_guard<std::mutex> guard(lock);
        return scans;
    }
};

// Render the FunctionExpression itself so that the outer query can override
// the alias. The host parses a single call and checks each literal argument.
// A process-local invocation travels by handle instead. The package's
// ToString() must never turn a pointer literal into host SQL.
std::string render(Function &fn, const std::shared_ptr<Context> &context,
                   const std::shared_ptr<void> &issuer, const std::shared_ptr<void> &owner) {
    auto *ref = owner.get();
    if (at<uint8_t>(ref, 8) != 5) throw std::runtime_error("expected a C++ replacement table function");
    if (at<void *>(ref, 48) || !at<Path>(ref, 80).empty() ||
        at<void *>(ref, 128) || at<uint8_t>(ref, 136))
        throw std::runtime_error("unsupported C++ replacement table modifiers");
    auto *expr = at<void *>(ref, 104);
    if (!expr || at<uint8_t>(expr, 8) != 140 || at<uint8_t>(expr, 9) != 9)
        throw std::runtime_error("expected a C++ replacement function expression");
    using Render = std::string (*)(const void *);
    std::string sql;
    if (auto call = opaque_call(*fn.module, owner)) {
        call->registration = issuer;
        call->client = context;
        sql = at<OpaqueScans>(fn.data.get()).issue(std::move(call));
    } else sql = at<Render>(at<void *>(expr), 8 * sizeof(void *))(expr);
    const auto &alias = at<std::string>(ref, 16);
    if (sql.empty() || sql.find('\0') != sql.npos || alias.find('\0') != alias.npos)
        throw std::runtime_error("invalid C++ replacement table call");
    if (alias.size() >= max_bytes || sql.size() > max_bytes - alias.size() - (alias.empty() ? 0 : 1))
        throw std::runtime_error("replacement scan exceeds 1 MiB");
    return alias.empty() ? sql : alias + '\0' + sql;
}

bool try_scans(ib_call &call, const ReplacementScans &scans, const std::shared_ptr<Context> &ctx, Input &input) {
    for (const auto &owner : scans) {
        if (!owner || !at<Scan>(owner.get()).replace)
            throw std::runtime_error("missing C++ replacement scan callback");
        auto &scan = at<Scan>(owner.get());
        std::shared_ptr<void> ref(scan.replace(ctx->client(), input, scan.data));
        if (!ref) continue;
        auto result = std::make_unique<std::string>(render(at<Function>(call.user), ctx, owner, ref));
        at<ib_string>(call.out->data) = {result->data(), result->size()};
        *call.out->valid = 1;
        call.owner = result.release();
        call.release = [](void *p) { delete static_cast<std::string *>(p); };
        return true;
    }
    return false;
}

int32_t invoke(ib_call *call) {
    return guarded(call, [&] {
        if (call->count != 1 || call->argc != 1 || !call->args || !call->out ||
            call->args->type != IB_VARCHAR || !*call->args->valid || call->out->type != IB_VARCHAR)
            throw std::runtime_error("invalid C++ replacement scan call");
        *call->out->valid = 0;
        Input input(components(at<ib_string>(call->args->data)));
        auto &fn = at<Function>(call->user);
        auto context = std::make_shared<Context>(*fn.module, Context::Role::bind);
        auto *local = client_replacements(*fn.module, context->client());
        if (!local || try_scans(*call, ReplacementScans(*local), context, input)) return;
        auto scans = at<DatabaseScans>(fn.definition.get()).snapshot();
        try_scans(*call, scans, context, input);
    });
}
}

void publish_replacements(Module &m, const ReplacementScans &scans, std::mutex &lock) {
    // Connection callbacks can install scans even when DBConfig has none.
    auto database = std::make_shared<DatabaseScans>(DatabaseScans{scans, lock});
    if (database->snapshot().empty() && connection_hooks(m).empty()) return;
    auto fn = std::make_unique<Function>();
    fn->module = &m;
    fn->name = m.name;
    fn->args = {IB_VARCHAR};
    fn->desc.kind = IB_REPLACEMENT;
    fn->desc.flags = IB_REPLACEMENT_PATH;
    fn->desc.result = IB_VARCHAR;
    fn->desc.scalar = invoke;
    fn->definition = std::move(database);
    auto opaque = std::make_shared<OpaqueScans>();
    fn->data = opaque;
    publish_opaque_scans(m, opaque);
    add_hook(m, "opaque", [opaque](const auto &action, const auto &, const auto &) -> std::optional<std::string> {
        if (action != "end") throw std::runtime_error("unknown opaque table operation");
        opaque->pending.clear();
        return "";
    });
    m.add(std::move(fn));
}
}
