#include "duckpgq.hpp"
#include "connection.hpp"
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace duckdb {
// This state belongs to one Iceblood session. The pinned package's public
// callbacks own vertex allocation, updates, inspection and explicit deletion.
// The remaining arrays are released at session close. No graph DDL, edge
// construction, traversal or raw pointer access is given this registry.
struct CSR {
    std::atomic<int64_t> *vertices = nullptr;
    std::vector<int64_t> edges, ids, weights;
    std::vector<double> doubles;
    bool has_vertices = false, has_edges = false, has_weights = false;
    size_t slots = 0;
    ~CSR() { delete[] vertices; }
};
static_assert(sizeof(CSR) == 120 && offsetof(CSR, slots) == 112 && offsetof(CSR, has_vertices) == 104);

struct ClientContextState { virtual ~ClientContextState() = default; };
struct DuckPGQState final : ClientContextState {
    // 2.0.1 callback order. A callback client ends after one batch, but
    // manual CSR ids remain live until delete_csr or session close.
    virtual void begin(void *) {}
    virtual void end() {
        for (auto id : pending) graphs.erase(id);
        pending.clear();
        next = 0;
    }
    virtual void end(void *) { end(); }
    virtual void end(void *, void *) { end(); }
    virtual void statement(void *) {}
    virtual void finish(void *) {}
    virtual void finish(void *, void *) {}
    virtual void begin(void *, void *) {}
    virtual void commit(void *, void *) {}
    virtual void rollback(void *, void *) {}
    virtual void rollback(void *, void *, void *) {}
    virtual bool rebind() { return false; }
    virtual int planning_error(void *, void *, void *) { return 0; }
    virtual int finalize_prepare(void *, void *, uint8_t) { return 0; }
    virtual int rebind(void *, void *, int) { return 0; }
    virtual void profile(void *) {}
    virtual void start_task(void *) {}
    virtual void stop_task(void *) {}

    void *parse_data = nullptr;
    std::unordered_map<std::string, void *> properties;
    std::unordered_map<int32_t, std::unique_ptr<CSR>> graphs;
    std::mutex graph_lock;
    std::unordered_set<int32_t> pending;
    std::atomic<int32_t> next{0};
    std::mutex metadata_lock;
    std::atomic<bool> metadata_loaded{false};

    DuckPGQState() {
        // Checked against the exact source headers in cpp_duckpgq_layout.cpp.
        auto offset = [this](const void *p) {
            return reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(this);
        };
        if (offset(&parse_data) != 8 || offset(&properties) != 16 || offset(&graphs) != 72 ||
            offset(&graph_lock) != 128 || offset(&pending) != 176 || offset(&next) != 232 ||
            offset(&metadata_lock) != 240 || offset(&metadata_loaded) != 288)
            throw std::runtime_error("incompatible DuckPGQ state layout");
    }
};
static_assert(sizeof(DuckPGQState) == 296);
}

namespace ibcpp {
// A worker dispatches requests serially but can retain several table cursors.
// Keep reader counts outside the ABI object. The signed scanner looks up
// its id again on every fetch using an offset from the preceding batch.
struct PGQSession {
    duckdb::DuckPGQState state;
    std::unordered_map<int32_t, size_t> readers;

    struct Reader {
        std::shared_ptr<PGQSession> session;
        int32_t id;
        Reader(const std::shared_ptr<PGQSession> &owner, int32_t key) : session(owner), id(key) {
            ++session->readers[id];
        }
        Reader(const Reader &) = delete;
        ~Reader() {
            auto it = session->readers.find(id);
            if (--it->second == 0) session->readers.erase(it);
        }
    };
};

bool pgq_vertex_function(const Function &fn) {
    auto *m = fn.module;
    if (!m || !m->standalone_cpp || m->version != "v2.0.1" || m->name != "duckpgq" ||
        m->package_version != "7e300af593") return false;
    if (fn.desc.kind == IB_TABLE)
        return fn.name == "get_csr_v" && fn.args.size() == 1 && fn.args[0] == IB_INTEGER;
    if (fn.desc.kind != IB_SCALAR) return false;
    if (fn.name == "create_csr_vertex")
        return fn.args == std::vector<uint64_t>{IB_INTEGER, IB_BIGINT, IB_BIGINT, IB_BIGINT} &&
               fn.desc.result == IB_BIGINT;
    return fn.args.size() == 1 && fn.args[0] == IB_INTEGER &&
           ((fn.name == "csr_get_w_type" && fn.desc.result == IB_INTEGER) ||
            (fn.name == "delete_csr" && fn.desc.result == IB_BOOL));
}

namespace {
// Validate the full batch before allowing a callback to update any slot.
// The package allocates two leading entries and uses one size per chunk.
int64_t lane(const ib_vector &v, size_t row) {
    if (!v.valid || !v.valid[row] || !v.data) throw std::runtime_error("missing DuckPGQ CSR argument");
    return static_cast<const int64_t *>(v.data)[row];
}

void check_vertices(const duckdb::DuckPGQState &state, const ib_call &call, int32_t id) {
    const auto count = lane(call.args[1], 0);
    constexpr size_t budget = (1ULL << 30) / sizeof(std::atomic<int64_t>);
    if (count < 0 || static_cast<uint64_t>(count) > budget - 2)
        throw std::runtime_error("invalid DuckPGQ CSR vertex count");
    const size_t slots = static_cast<size_t>(count) + 2;
    auto existing = state.graphs.find(id);
    if (existing != state.graphs.end()) {
        auto &csr = *existing->second;
        if (!csr.has_vertices || csr.slots != slots)
            throw std::runtime_error("DuckPGQ CSR vertex count changed");
    } else {
        size_t left = budget - slots;
        if (state.graphs.size() >= 65535) throw std::runtime_error("too many DuckPGQ CSRs");
        for (auto &entry : state.graphs) {
            if (entry.second->slots > left) throw std::runtime_error("DuckPGQ CSR memory limit exceeded");
            left -= entry.second->slots;
        }
    }
    for (size_t i = 0; i < call.count; ++i) {
        auto source = lane(call.args[2], i);
        if (lane(call.args[1], i) != count || source < 0 || source >= count || lane(call.args[3], i) < 0)
            throw std::runtime_error("invalid DuckPGQ CSR vertex or degree");
    }
}
}

void attach_pgq_vertices(Context &ctx, const Function &fn, const ib_call &call) {
    if (!call.count || !call.args || call.argc != fn.args.size() || !call.other ||
        !(*static_cast<const uint64_t *>(call.other) & 1))
        throw std::runtime_error("DuckPGQ requires a constant CSR id");
    for (size_t i = 0; i < call.argc; ++i)
        if (call.args[i].type != fn.args[i]) throw std::runtime_error("invalid DuckPGQ CSR argument type");
    const auto id = lane(call.args[0], 0);
    if (id < INT32_MIN || id > INT32_MAX) throw std::runtime_error("invalid DuckPGQ CSR id");
    for (size_t i = 1; i < call.count; ++i)
        if (lane(call.args[0], i) != id) throw std::runtime_error("DuckPGQ CSR id changed within a batch");

    // The adapter's catalog transaction is read-only. Discover the same
    // empty property catalog as a read-only connection without a backing
    // table. Never mask an existing catalog with an empty client state.
    Query tables("select table_name from information_schema.tables "
                 "where table_catalog = current_database() and table_schema = current_schema() "
                 "and table_type = 'BASE TABLE' and lower(table_name) = '__duckpgq_internal' limit 1", true);
    if (tables.count()) throw std::runtime_error("persisted DuckPGQ property graphs are unsupported");
    auto &session = fn.module->pgq_vertices;
    if (!session) {
        auto fresh = std::make_shared<PGQSession>();
        fresh->state.metadata_loaded.store(true, std::memory_order_release);
        session = std::move(fresh);
    }
    const auto key = static_cast<int32_t>(id);
    std::shared_ptr<void> owner = session;
    if (fn.name == "get_csr_v") {
        owner = std::make_shared<PGQSession::Reader>(session, key);
    } else if (fn.name == "create_csr_vertex" || fn.name == "delete_csr") {
        if (session->readers.count(key))
            throw std::runtime_error("cannot modify a DuckPGQ CSR while scanning its vertices");
        if (fn.name == "create_csr_vertex") check_vertices(session->state, call, key);
    }
    // The cursor client owns its registry until the last batch or early
    // close, including when bind, global initialization or fetch fails.
    ctx.register_state("duckpgq", std::shared_ptr<void>(owner, &session->state));
}
}
