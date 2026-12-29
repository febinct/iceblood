#include "duckpgq.hpp"
#include "connection.hpp"
#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace duckdb {
// Signed callbacks allocate and populate all CSR arrays. Property graph
// metadata is resolved by the host. No raw pointer scan shares this state.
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
    // 2.0.1 callback order. Client end is a batch boundary. PGQSession
    // performs deferred deletion at the host statement boundary.
    virtual void begin(void *) {}
    virtual void end() {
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
    std::string statement;
    std::unordered_set<int32_t> consumed;
    // After the package turns degrees into insertion cursors, the original
    // partition ends are no longer recoverable from those cursors.
    std::unordered_map<int32_t, std::vector<int64_t>> ends;

    void advance() {
        Query q("select token from iceblood_statement_id()", true);
        if (q.count() != 1 || q.types.size() != 1 || q.types[0].id() != 25)
            throw std::runtime_error("invalid DuckPGQ statement identity");
        auto token = q.value(0, 0);
        if (token.is_null || token.bytes().empty()) throw std::runtime_error("missing DuckPGQ statement identity");
        if (statement == token.bytes()) return;
        for (auto id : consumed)
            if (readers.count(id)) throw std::runtime_error("DuckPGQ CSR still being scanned");
        for (auto id : consumed) {
            state.graphs.erase(id);
            ends.erase(id);
        }
        consumed.clear();
        statement = token.bytes();
    }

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

bool pgq_csr_function(const Function &fn) {
    auto *m = fn.module;
    if (!m || !m->standalone_cpp || m->version != "v2.0.1" || m->name != "duckpgq" ||
        m->package_version != "7e300af593") return false;
    const auto &a = fn.args;
    if (a.empty() || a[0] != IB_INTEGER) return false;
    if (fn.desc.kind == IB_TABLE)
        return a.size() == 1 && (fn.name == "get_csr_v" || fn.name == "get_csr_e" || fn.name == "get_csr_w");
    if (fn.desc.kind != IB_SCALAR) return false;
    const auto result = fn.desc.result;
    if (a.size() == 1)
        return (fn.name == "csr_get_w_type" && result == IB_INTEGER) ||
               (fn.name == "delete_csr" && result == IB_BOOL);
    if (fn.name == "reachability")
        return a == std::vector<uint64_t>{IB_INTEGER, IB_BOOL, IB_BIGINT, IB_BIGINT, IB_BIGINT} &&
               result == IB_BOOL;
    if (fn.name == "create_csr_edge") {
        if ((a.size() != 7 && a.size() != 8) || result != IB_INTEGER) return false;
        for (size_t i = 1; i < 7; ++i) if (a[i] != IB_BIGINT) return false;
        return a.size() == 7 || a[7] == IB_BIGINT || a[7] == IB_DOUBLE;
    }
    for (size_t i = 1; i < a.size(); ++i) if (a[i] != IB_BIGINT) return false;
    if (a.size() == 2)
        return (fn.name == "pagerank" && result == IB_DOUBLE) ||
               (fn.name == "weakly_connected_component" && result == IB_BIGINT) ||
               (fn.name == "local_clustering_coefficient" && result == IB_FLOAT);
    if (a.size() == 4) {
        if (fn.name == "cheapest_path_length") return result == IB_ANY && (fn.desc.flags & IB_RESOLVE_SCALAR);
        if (fn.name == "create_csr_vertex" || fn.name == "iterativelength" || fn.name == "iterativelength2" ||
            fn.name == "iterativelengthbidirectional") return result == IB_BIGINT;
    }
    if (a.size() == 6 && fn.name == "iterativelengthbounded") return result == IB_BIGINT;
    if ((a.size() == 4 && fn.name == "shortestpath") || (a.size() == 6 && fn.name == "shortestpathbounded")) {
        const auto index = result - IB_NESTED(0);
        if (index >= m->shapes.size()) return false;
        const auto &shape = m->shapes[index];
        return shape.kind == IB_LIST && shape.count == 1 && shape.fields[0].type == IB_BIGINT;
    }
    return false;
}

namespace {
// The package holds flat arrays and uses the first row's dimensions for
// the entire chunk. Validate every row before any package mutation.
int64_t lane(const ib_vector &v, size_t row) {
    if (!v.valid || !v.valid[row] || !v.data) throw std::runtime_error("missing DuckPGQ CSR argument");
    return static_cast<const int64_t *>(v.data)[row];
}

constexpr uint64_t budget = 1ULL << 30;

void check_memory(const PGQSession &session, uint64_t extra) {
    for (auto &entry : session.state.graphs) {
        const auto &g = *entry.second;
        extra += g.slots * sizeof(*g.vertices);
        extra += (g.edges.capacity() + g.ids.capacity() + g.weights.capacity() + g.doubles.capacity()) * 8;
    }
    for (auto &entry : session.ends) extra += entry.second.capacity() * sizeof(int64_t);
    if (extra > budget) throw std::runtime_error("DuckPGQ CSR memory limit exceeded");
}

void check_vertices(const PGQSession &session, const ib_call &call, int32_t id) {
    const auto count = lane(call.args[1], 0);
    if (count < 0 || static_cast<uint64_t>(count) > budget / sizeof(std::atomic<int64_t>) - 2)
        throw std::runtime_error("invalid DuckPGQ CSR vertex count");
    const size_t slots = static_cast<size_t>(count) + 2;
    const auto &graphs = session.state.graphs;
    auto existing = graphs.find(id);
    if (existing != graphs.end()) {
        auto &csr = *existing->second;
        if (!csr.has_vertices || csr.slots != slots)
            throw std::runtime_error("DuckPGQ CSR vertex count changed");
        if (csr.has_edges) throw std::runtime_error("cannot change DuckPGQ degrees after edge creation");
    } else {
        if (graphs.size() >= 65535) throw std::runtime_error("too many DuckPGQ CSRs");
        check_memory(session, slots * sizeof(std::atomic<int64_t>));
    }
    for (size_t i = 0; i < call.count; ++i) {
        auto source = lane(call.args[2], i);
        if (lane(call.args[1], i) != count || source < 0 || source >= count || lane(call.args[3], i) < 0)
            throw std::runtime_error("invalid DuckPGQ CSR vertex or degree");
    }
}

const duckdb::CSR &graph(const PGQSession &session, int32_t id) {
    auto it = session.state.graphs.find(id);
    if (it == session.state.graphs.end() || !it->second->has_vertices)
        throw std::runtime_error("DuckPGQ CSR not found");
    return *it->second;
}

void check_edges(PGQSession &session, const ib_call &call, int32_t id) {
    auto &g = graph(session, id);
    const int64_t vertices = g.slots - 2;
    auto *args = call.args;
    const auto edges = lane(args[2], 0);
    const auto weight = call.argc == 8 ? args[7].type : 0;
    if (edges <= 0 || static_cast<uint64_t>(edges) > budget / 16)
        throw std::runtime_error("invalid DuckPGQ CSR edge count");
    std::vector<int64_t> fresh;
    if (!g.has_edges) {
        check_memory(session, vertices * 8 + edges * (weight ? 24 : 16));
        fresh.reserve(vertices);
        int64_t total = 0;
        for (int64_t i = 0; i < vertices; ++i) {
            const auto degree = g.vertices[i + 2].load();
            if (degree < 0 || degree > edges - total)
                throw std::runtime_error("DuckPGQ CSR degrees exceed edge count");
            total += degree;
            fresh.push_back(total);
        }
        if (total != edges) throw std::runtime_error("DuckPGQ CSR degree sum differs from edge count");
    } else if (g.edges.size() != static_cast<size_t>(edges) || g.ids.size() != g.edges.size() ||
               (weight == IB_BIGINT ? g.weights.size() != g.edges.size() :
                weight == IB_DOUBLE ? g.doubles.size() != g.edges.size() : g.has_weights)) {
        throw std::runtime_error("DuckPGQ CSR edge count or weight type changed");
    }
    const auto &ends = g.has_edges ? session.ends.at(id) : fresh;
    std::unordered_map<int64_t, int64_t> added;
    for (size_t i = 0; i < call.count; ++i) {
        auto src = lane(args[4], i), dst = lane(args[5], i);
        if (lane(args[1], i) != vertices || lane(args[2], i) != edges || lane(args[3], i) != edges ||
            src < 0 || src >= vertices || dst < 0 || dst >= vertices || lane(args[6], i) < 0)
            throw std::runtime_error("invalid DuckPGQ CSR edge or dimensions");
        auto pos = g.has_edges ? g.vertices[src + 1].load() : (src ? ends[src - 1] : 0);
        if (++added[src] > ends[src] - pos) throw std::runtime_error("DuckPGQ CSR source degree exceeded");
        // The callback returns each weight as INTEGER. Negative cycles do
        // not terminate in its Bellman-Ford implementation.
        if (weight == IB_DOUBLE) {
            if (!args[7].valid || !args[7].valid[i] || !args[7].data)
                throw std::runtime_error("missing DuckPGQ CSR weight");
            const auto x = static_cast<const double *>(args[7].data)[i];
            if (!std::isfinite(x) || x < 0 || x > INT32_MAX)
                throw std::runtime_error("invalid DuckPGQ CSR weight");
        } else if (weight == IB_BIGINT) {
            auto x = lane(args[7], i);
            if (x < 0 || x > INT64_MAX / 2 / vertices) throw std::runtime_error("invalid DuckPGQ CSR weight");
        }
    }
    if (!g.has_edges) session.ends[id] = std::move(fresh);
}

void check_complete(const PGQSession &session, const duckdb::CSR &g, int32_t id) {
    if (!g.has_edges) {
        // An edgeless graph has no edge callback to run. All its offsets
        // must be zero before a traversal may dereference the edge vector.
        for (size_t i = 2; i < g.slots; ++i)
            if (g.vertices[i].load()) throw std::runtime_error("incomplete DuckPGQ CSR");
        return;
    }
    const auto &ends = session.ends.at(id);
    for (size_t i = 0; i < ends.size(); ++i)
        if (g.vertices[i + 1].load() != ends[i]) throw std::runtime_error("incomplete DuckPGQ CSR");
}

// The package expands outgoing edges from both endpoints. Without
// reverse edges, two paths to a common sink would look like a path.
void check_symmetric(const PGQSession &session, const duckdb::CSR &g) {
    using Pair = std::pair<int64_t, int64_t>;
    check_memory(session, g.edges.size() * sizeof(Pair));
    std::vector<Pair> edges;
    edges.reserve(g.edges.size());
    for (size_t i = 0; i + 2 < g.slots; ++i)
        for (auto j = g.vertices[i].load(); j < g.vertices[i + 1].load(); ++j)
            edges.emplace_back(i, g.edges[j]);
    std::sort(edges.begin(), edges.end());
    for (auto &e : edges)
        if (!std::binary_search(edges.begin(), edges.end(), Pair{e.second, e.first}))
            throw std::runtime_error("DuckPGQ bidirectional traversal requires a symmetric CSR");
}

void check_traversal(PGQSession &session, const Function &fn, const ib_call &call, int32_t id, bool execute) {
    auto &g = graph(session, id);
    if (fn.name == "cheapest_path_length" && !g.has_weights)
        throw std::runtime_error("DuckPGQ cheapest path requires a weighted CSR");
    if (!execute) return; // The resolver receives NULLs for nonconstant arguments.
    if (!session.consumed.count(id)) check_complete(session, g, id);
    const auto vertices = static_cast<int64_t>(g.slots - 2);
    auto *args = call.args;
    const bool reach = fn.name == "reachability";
    const size_t size = reach ? 2 : 1;
    auto valid = [vertices](int64_t x) { return x >= 0 && x < vertices; };
    if (fn.name == "iterativelengthbidirectional") check_symmetric(session, g);
    // This version checks id + 1 against the number of registered graphs.
    if (fn.name == "iterativelength" && (id == INT32_MAX ||
        static_cast<uint64_t>(id + 1) > session.state.graphs.size()))
        throw std::runtime_error("invalid DuckPGQ iterative length id (use iterativelength2 for sparse ids)");
    uint64_t lower = 0;
    for (size_t i = 0; i < call.count; ++i) {
        if (call.argc == 2) {
            if (!valid(lane(args[1], i))) throw std::runtime_error("invalid DuckPGQ traversal vertex");
            continue;
        }
        if (lane(args[size], i) != vertices || !valid(lane(args[size + 1], i)) ||
            !valid(lane(args[size + 2], i)) || (reach && lane(args[1], i) != lane(args[1], 0)))
            throw std::runtime_error("invalid DuckPGQ traversal dimensions or endpoints");
        if (call.argc == 6) {
            const int64_t lo = std::max<int64_t>(0, lane(args[4], i));
            if (lo > 1000000 || lane(args[5], i) == INT64_MAX)
                throw std::runtime_error("DuckPGQ path bound exceeds limit");
            lower = std::max(lower, static_cast<uint64_t>(lo));
        }
    }
    // The pinned package allocates two 512-lane parent arrays per vertex
    // for shortestpath and a separate distance matrix for weighted paths.
    // A bounded path can revisit every vertex once at each required level.
    uint64_t lanes = std::min<uint64_t>(call.count, 2048);
    uint64_t per_vertex = 512;
    if (fn.name == "shortestpath") per_vertex += 2 * 512 * 8;
    if (fn.name == "shortestpathbounded") per_vertex += 64 * lower;
    if (fn.name == "cheapest_path_length") per_vertex += (lanes + 256) * 8;
    uint64_t space = per_vertex * vertices;
    // List buffers are per chunk. Packed path strings (two BIGINTs per
    // step plus validity and capacity) survive for the entire host call.
    if (fn.name == "shortestpath" || fn.name == "shortestpathbounded")
        space += (32 * lanes + 48 * call.count) * (vertices + lower);
    check_memory(session, space);
    // Traversal binders mark the id for deletion. Keep it available to
    // sibling expressions and later chunks, including the last partial one.
    session.consumed.insert(id);
}

// The host resolves persisted graphs. The CSR callbacks use only their
// numeric ids, but must not hide a malformed property catalog on startup.
void check_catalog() {
    Query tables("select table_name from information_schema.tables "
                 "where table_catalog = current_database() and table_schema = 'main' "
                 "and table_type = 'BASE TABLE' and lower(table_name) = '__duckpgq_internal' limit 1", true);
    if (!tables.count()) return;
    Query columns("select lower(column_name), upper(data_type) from information_schema.columns "
                  "where table_catalog = current_database() and table_schema = 'main' "
                  "and lower(table_name) = '__duckpgq_internal' order by ordinal_position", true);
    static constexpr const char *names[] = {
        "property_graph", "table_name", "label", "is_vertex_table", "source_table", "source_pk", "source_fk",
        "destination_table", "destination_pk", "destination_fk", "discriminator", "sub_labels", "catalog", "schema",
        "source_catalog", "source_schema", "destination_catalog", "destination_schema", "properties", "column_aliases",
        "graph_catalog", "graph_schema", "verified"
    };
    constexpr auto error = "incompatible metadata for persisted DuckPGQ property graphs";
    if (columns.count() != std::size(names)) throw std::runtime_error(error);
    for (size_t i = 0; i < std::size(names); ++i) {
        const char *type = i == 3 || i == 22 ? "BOOLEAN" :
            i == 5 || i == 6 || i == 8 || i == 9 || i == 11 || i == 18 || i == 19 ? "VARCHAR[]" : "VARCHAR";
        if (columns.value(0, i).bytes() != names[i] || columns.value(1, i).bytes() != type)
            throw std::runtime_error(error);
    }
}
}

void attach_pgq_csr(Context &ctx, const Function &fn, const ib_call &call, bool execute) {
    if (!call.count || !call.args || call.argc != fn.args.size() || !call.other ||
        !(*static_cast<const uint64_t *>(call.other) & 1))
        throw std::runtime_error("DuckPGQ requires a constant CSR id");
    for (size_t i = 0; i < call.argc; ++i)
        if (call.args[i].type != fn.args[i]) throw std::runtime_error("invalid DuckPGQ CSR argument type");
    const auto id = lane(call.args[0], 0);
    if (id < INT32_MIN || id > INT32_MAX) throw std::runtime_error("invalid DuckPGQ CSR id");
    for (size_t i = 1; i < call.count; ++i)
        if (lane(call.args[0], i) != id) throw std::runtime_error("DuckPGQ CSR id changed within a batch");

    auto &session = fn.module->pgq_vertices;
    if (!session) {
        session = std::make_shared<PGQSession>();
        session->state.metadata_loaded.store(true, std::memory_order_release);
    }
    session->advance();
    check_catalog();
    const auto key = static_cast<int32_t>(id);
    std::shared_ptr<void> owner = session;
    if (fn.desc.kind == IB_TABLE) {
        if (execute) owner = std::make_shared<PGQSession::Reader>(session, key);
    } else if (fn.name == "create_csr_vertex" || fn.name == "create_csr_edge" || fn.name == "delete_csr") {
        if (session->readers.count(key))
            throw std::runtime_error("cannot modify a DuckPGQ CSR while scanning its vertices, edges or weights");
        if (session->consumed.count(key))
            throw std::runtime_error("cannot modify a DuckPGQ CSR during traversal");
        if (fn.name == "create_csr_vertex") check_vertices(*session, call, key);
        else if (fn.name == "create_csr_edge") check_edges(*session, call, key);
        else session->ends.erase(key);
    } else if (fn.name != "csr_get_w_type") {
        check_traversal(*session, fn, call, key, execute);
    }
    // A cursor owns its lease until the last fetch or early close, including
    // when the signed bind, global initialization or fetch throws.
    ctx.register_state("duckpgq", std::shared_ptr<void>(owner, &session->state));
}
}
