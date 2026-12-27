#include "profiling.hpp"
#include "client_services.hpp"
#include "connection.hpp"
#include "constants.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include <charconv>
#include <cmath>
#include <fnmatch.h>
#include <type_traits>
#include <set>
#include <unordered_set>

namespace ibcpp {
namespace {
using Shared = std::shared_ptr<void>;
using String = std::string;
using Strings = std::vector<String>;
using Values = std::unordered_map<String, Value>;
using Owned = std::unique_ptr<void, Destroy>;
// std::function forwards a by-value pointer by address. The package's
// invoker takes a ClientContext reference, with no pointer temporary.
using Factory = std::function<Owned(duckdb::ClientContext &)>;
using Guard = std::lock_guard<std::mutex>;

Metrics &manager(Module &m) { return *at<Metrics *>(m.db, m.version == "v2.0.0" ? 1832 : 1888); }
bool registered(const Metrics &metrics, const String &key) {
    for (auto &d : metrics.registered) if (d.name == key) return true;
    return false;
}

struct Gathered {
    bool all = false;
    std::unordered_set<String> exact;
    std::set<String> prefixes;
    Strings globs;
    Values values;

    explicit Gathered(const Strings &patterns) {
        for (auto &p : patterns) {
            auto wildcard = p.find_first_of("*?[");
            if (p == "*") all = true;
            else if (wildcard == String::npos) exact.insert(p);
            else if (wildcard + 1 == p.size() && p.back() == '*') prefixes.insert(p.substr(0, wildcard));
            else globs.push_back(p);
        }
    }
    bool tracks(const String &key) const {
        if (all || exact.count(key)) return true;
        for (auto &prefix : prefixes) if (!key.compare(0, prefix.size(), prefix)) return true;
        for (auto &glob : globs) if (!fnmatch(glob.c_str(), key.c_str(), 0)) return true;
        return false;
    }
};

// Packages constructing a ThreadContext consult QueryProfiler::IsEnabled
// through ClientData. Even with profiling off, file I/O updates live counters.
// 2.0.1 added a tracked-pattern pointer, six counters and synchronized metrics.
struct Timing {
    uint64_t duration;
    int64_t start, end;
    bool bounded;
};
struct MetricMaps {
    std::unordered_map<std::string, Timing> timings;
    std::unordered_map<std::string, uint64_t> counters;
};
struct CurrentMetricMaps {
    std::mutex lock;
    MetricMaps maps;
    std::unordered_map<std::string, Value> values;
};
template<bool current> struct Profiler {
    void *client;
    std::atomic<bool> running{false};
    bool started = false;
    std::mutex lock;
    bool required = false;
    void *tree_and_metrics[current ? 3 : 2]{};
    uint64_t peak_memory = 0, peak_stream = 0, peak_temp = 0;
    double blocked = 0;
    std::string query;
    std::atomic<uint64_t> live[current ? 9 : 3]{};
    std::conditional_t<current, CurrentMetricMaps, MetricMaps> metrics;
    void *timer = nullptr, *result = nullptr;
    std::unordered_map<void *, void *> tree;
    bool explain_analyze = false, finalized = false;

    explicit Profiler(void *client) : client(client) {}
};
static_assert(sizeof(Profiler<false>) == 368 && sizeof(Profiler<true>) == 528);

struct Operator {
    String name;
    uint8_t type = 0;
    double seconds = 0;
    uint64_t rows = 0, size = 0, memory = 0, temporary = 0, scanned = 0, groups = 0, total = 0;
};
template<bool current> struct Info : Operator { ProfileExtra extra; };
template<> struct Info<true> : Operator {
    uint64_t bytes = 0;
    bool reported = false;
    ProfileExtra extra;
};
template<bool current> struct Node {
    virtual ~Node() = default;
    Info<current> info;
    uint64_t depth;
    std::vector<std::unique_ptr<Node>> children;
};
static_assert(sizeof(Node<true>) == 240 && sizeof(Node<false>) == 224);

struct Fields {
    const String &data;
    size_t pos = 0;
    String next() {
        if (pos > data.size()) throw std::runtime_error("incomplete extension profile");
        auto end = data.find('\0', pos);
        auto s = data.substr(pos, end - pos);
        pos = end == data.npos ? data.size() + 1 : end + 1;
        return s;
    }
    template<class T> T number() {
        auto s = next();
        T n;
        auto end = s.data() + s.size();
        auto result = std::from_chars(s.data(), end, n);
        if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(n))
            throw std::runtime_error("invalid extension profile number");
        if constexpr (std::is_signed_v<T>) if (n < 0) throw std::runtime_error("negative extension profile number");
        return n;
    }
};

template<bool current> std::unique_ptr<Node<current>> read_node(Fields &fields, size_t depth) {
    if (depth > 512) throw std::runtime_error("extension profile exceeds 512 levels");
    static const std::unordered_map<String, uint8_t> ids{
        {"ORDER_BY", 1}, {"TOP_N", 5}, {"UNNEST", 7}, {"UNGROUPED_AGGREGATE", 8}, {"HASH_GROUP_BY", 9},
        {"FILTER", 13}, {"PROJECTION", 14}, {"TABLE_SCAN", 22}, {"CSV_SCAN", 22}, {"PARQUET_SCAN", 22},
        {"JSON_SCAN", 22}, {"EXPRESSION_SCAN", 30}, {"HASH_JOIN", 34}, {"RESULT_COLLECTOR", 78}};
    auto node = std::make_unique<Node<current>>();
    node->depth = depth;
    auto &info = node->info;
    info.name = fields.next();
    auto id = ids.find(info.name);
    if (id != ids.end()) info.type = id->second;
    info.rows = fields.number<uint64_t>();
    info.seconds = fields.number<double>();
    if (fields.number<uint64_t>()) {
        info.scanned = fields.number<uint64_t>();
        info.groups = fields.number<uint64_t>();
        info.total = fields.number<uint64_t>();
        auto bytes = fields.number<uint64_t>();
        if constexpr (current) { info.bytes = bytes; info.reported = true; }
    }
    for (auto n = fields.number<uint64_t>(); n; --n) {
        auto key = fields.next();
        info.extra.add(std::move(key), fields.next());
    }
    for (auto n = fields.number<uint64_t>(); n; --n)
        node->children.push_back(read_node<current>(fields, depth + 1));
    return node;
}

// Contexts are per bind, batch or cursor. Merge their counters into one
// statement, never into a subsequent statement if a client is retained.
struct Run {
    Strings patterns;
    String format, sql;
    std::mutex lock;
    MetricMaps totals;
    Values values;
    std::vector<std::pair<String, ProfileExtra>> scans;
    std::exception_ptr error;
};
struct Service {
    Names<Shared> renderers;
    std::shared_ptr<Run> run;
    std::unique_ptr<Context> observer;
};

// The active statement prefix is read by client state at QueryBegin.
// It has query text but no DuckDB prepared statement or executor.
struct Active {
    String sql;
    Shared prepared;
    void *executor = nullptr, *progress = nullptr;
    bool collected = false;
    Shared format;
    uint8_t lifetime = 0;
    bool started = true;
    void *handle = nullptr;
    bool submitting = false, outside = false;
    void *result = nullptr;
    std::vector<void *> statements;
    uint64_t next = 0;
};

template<bool current> struct Session : Profiler<current> {
    std::shared_ptr<Run> run;
    Gathered gathered;
    Active active;
    std::unique_ptr<Node<current>> root;

    Session(void *client, std::shared_ptr<Run> state)
        : Profiler<current>(client), run(std::move(state)), gathered(run->patterns) {
        this->running = this->started = this->required = true;
        this->tree_and_metrics[1] = &gathered;
    }
    ~Session() {
        Guard guard(run->lock);
        try {
            auto merge = [&](MetricMaps &maps, Values &values) {
                for (auto &p : maps.counters) run->totals.counters[p.first] += p.second;
                for (auto &p : maps.timings) run->totals.timings[p.first].duration += p.second.duration;
                for (auto &p : values) run->values[p.first] = std::move(p.second);
            };
            if constexpr (current) {
                Guard guard(this->metrics.lock);
                merge(this->metrics.maps, this->metrics.values);
            } else merge(this->metrics, gathered.values);
        } catch (...) { run->error = std::current_exception(); }
    }
};

struct Sink {
    virtual ~Sink() = default;
    virtual void write(const String &text, int) {
        if (text.size() > (64u << 20) - output.size()) throw std::runtime_error("extension profile exceeds 64 MiB");
        output += text;
    }
    bool hidden = false;
    uint64_t width = 0;
    String output;
};

template<bool current> String render(Module &m, void *client, const Factory &factory, Fields fields) {
    auto &data = duckdb::ClientData::Get(at<duckdb::ClientContext>(client));
    auto &p = at<Session<current>>(at<Shared>(&data).get());
    auto total = fields.number<uint64_t>();
    auto &metrics = p.gathered;
    auto number = [&](const String &key, uint64_t value) {
        if (!metrics.tracks(key)) return;
        auto &v = metrics.values[key];
        v.type = make_type(m, IB_UBIGINT);
        v.is_null = false;
        v.data.lo = value;
    };
    auto elapsed = [&](const String &key, double seconds) {
        if (!metrics.tracks(key)) return;
        auto &v = metrics.values[key];
        v.type = make_type(m, IB_DOUBLE);
        v.is_null = false;
        std::memcpy(&v.data.lo, &seconds, sizeof(seconds));
    };
    if (metrics.tracks("query.sql")) {
        auto &v = metrics.values["query.sql"];
        v.type = make_type(m, IB_VARCHAR);
        v.set_bytes(p.query);
    }
    for (auto count = fields.number<uint64_t>(); count; --count) {
        auto key = fields.next();
        if (key.find("_time") != String::npos || !key.compare(0, 10, "optimizer.") ||
            !key.compare(0, 8, "planner.") || !key.compare(0, 17, "physical_planner.")) {
            auto value = fields.number<double>();
            elapsed(key, value);
            if (key == "system.blocked_thread_time") p.blocked = value;
        } else {
            auto value = fields.number<uint64_t>();
            number(key, value);
            if (key == "system.peak_buffer_memory") p.peak_memory = value;
            if (key == "io.total_bytes_read") p.live[0] = value;
            if (key == "io.total_bytes_written") p.live[current ? 3 : 1] = value;
            if constexpr (current) {
                if (key == "system.total_bytes_spilled") p.live[6] = value;
                if (key == "query.total_bytes_scanned") p.live[7] = value;
            }
        }
    }
    p.root = read_node<current>(fields, 0);
    if (fields.pos <= fields.data.size()) throw std::runtime_error("trailing extension profile fields");
    {
        Guard guard(p.lock);
        p.tree_and_metrics[0] = p.root.get();
        if constexpr (current) {
            Guard metrics_guard(p.metrics.lock);
            p.metrics.maps.timings["query.total_time"].duration = total;
        } else p.metrics.timings["query.total_time"].duration = total;
        p.running = false;
        p.finalized = true;
    }
    auto renderer = factory(at<duckdb::ClientContext>(client));
    if (!renderer) throw std::runtime_error("extension profiler returned no renderer");
    auto methods = at<void *>(renderer.get());
    Sink sink;
    // TreeRenderer::RenderProfiler and Finish. The string path keeps the
    // destination and all writes under the host's profiling_output policy.
    using Render = void (*)(void *, const void *, Sink &);
    at<Render>(methods, 9 * sizeof(void *))(renderer.get(), &p, sink);
    at<void (*)(void *)>(methods, 3 * sizeof(void *))(renderer.get());
    return std::move(sink.output);
}

String collect(Module &m, Run &run) {
    Guard guard(run.lock);
    if (run.error) std::rethrow_exception(run.error);
    String out;
    auto &mgr = manager(m);
    Guard registration(mgr.lock);
    auto append = [&](const String &key, char kind, const String &s) {
        if (key.empty() || key.find('\0') != key.npos || s.find('\0') != s.npos)
            throw std::runtime_error("invalid extension profile field");
        if (!out.empty()) out += '\0';
        out += key;
        out += '\0';
        out += kind;
        out += s;
    };
    for (auto &scan : run.scans) {
        append(scan.first, '@', std::to_string(scan.second.entries.size()));
        for (const auto &note : scan.second.entries) append(note.first, 's', note.second);
    }
    for (auto &d : mgr.registered) {
        auto &key = d.name;
        if (auto counter = run.totals.counters.find(key); counter != run.totals.counters.end())
            append(key, 'u', std::to_string(counter->second));
        else if (auto timing = run.totals.timings.find(key); timing != run.totals.timings.end())
            append(key, 'n', std::to_string(timing->second.duration));
        else if (auto found = run.values.find(key); found != run.values.end()) {
            auto &v = found->second;
            if (v.is_null) append(key, '-', "");
            else if (v.type.id() == 25) append(key, 's', v.bytes());
            else if (d.type == "uint64") append(key, 'u', render_scalar(v));
            else if (d.type == "double") append(key, 'd', render_scalar(v));
            else throw std::runtime_error("unsupported extension metric type: " + d.type);
        }
    }
    return out;
}

template<bool current> Shared make(Module &m, void *client, bool standalone, bool renderer, bool &enabled,
                                   String &format, Strings &patterns, void *&active) {
    auto s = static_cast<Service *>(m.profile_state.get());
    if (standalone || !s || !s->run) return std::make_shared<Profiler<current>>(client);
    auto p = std::make_shared<Session<current>>(client, s->run);
    enabled = true;
    patterns = p->run->patterns;
    if (renderer) {
        format = p->run->format;
        p->query = p->active.sql = p->run->sql;
        active = &p->active;
    } else format = "no_output";
    return p;
}
}

Shared make_profiler(Module &m, void *client, bool standalone, bool renderer,
                     bool &enabled, String &format, Strings &patterns, void *&active) {
    return (m.version == "v2.0.0" ? make<false> : make<true>)(m, client, standalone, renderer, enabled, format, patterns, active);
}

Context *profile_context(Module &m) {
    auto *s = static_cast<Service *>(m.profile_state.get());
    return s ? s->observer.get() : nullptr;
}

void profile_scan(void *client, const void *callbacks, void *bind, void *local, void *global, const String &name) {
    if (!at<Shared>(client, 16)) return;
    auto &ctx = at<duckdb::ClientContext>(client);
    if (!at<bool>(&duckdb::ClientConfig::GetConfig(ctx))) return;
    struct Input { void *client, *bind, *local, *global, *metrics; };
    auto callback = at<void (*)(Input &)>(callbacks, 96);
    if (!callback) return;
    auto &m = connection_module(&duckdb::DatabaseInstance::GetDatabase(ctx));
    auto *s = static_cast<Service *>(m.profile_state.get());
    if (!s || !s->run) return;
    auto invoke = [&](auto info) {
        info.type = 22; // TABLE_SCAN
        info.name = name;
        Input in{client, bind, local, global, &info};
        // The worker's close callback may have no error consumer. Retain
        // any failure for the statement's finish request in that case.
        try {
            callback(in);
            if (!info.extra.entries.empty()) {
                Guard guard(s->run->lock);
                s->run->scans.emplace_back(name, std::move(info.extra));
            }
        } catch (...) {
            Guard guard(s->run->lock);
            s->run->error = std::current_exception();
        }
    };
    if (m.version == "v2.0.0") invoke(Info<false>{});
    else invoke(Info<true>{});
}

void publish_profiling(Module &m, const Names<Shared> &renderers) {
    auto &metrics = manager(m);
    if (renderers.empty() && metrics.registered.empty()) return;
    auto service = std::make_shared<Service>();
    for (auto &entry : renderers) {
        if (entry.first.empty() || !entry.second || !at<Factory>(entry.second.get()))
            m.skip(entry.first, "missing extension profile renderer");
        else service->renderers.emplace(entry);
    }
    m.profile_state = service;
    add_hook(m, "profile", [service, &m](const String &action, const String &format, const String &payload) -> std::optional<String> {
        auto &s = *service;
        auto renderer = s.renderers.find(format);
        if (action == "find") return renderer != s.renderers.end() ? std::optional<String>("ok") : std::nullopt;
        if (action == "begin") {
            if (s.run) throw std::runtime_error("extension profile already active");
            if (!format.empty() && renderer == s.renderers.end()) return {};
            auto run = std::make_shared<Run>();
            run->format = format;
            Fields fields{payload};
            run->sql = fields.next();
            while (fields.pos <= payload.size()) run->patterns.push_back(fields.next());
            s.run = run;
            try {
                if (!format.empty()) s.observer = std::make_unique<Context>(m, Context::Role::profile);
            } catch (...) { s.run.reset(); throw; }
            return "ok";
        }
        if (!s.run || s.run->format != format) throw std::runtime_error("no matching extension profile");
        auto run = std::move(s.run);
        auto observer = std::move(s.observer);
        if (action == "abort") {
            if (observer) observer->fail("profiled statement failed");
            return "ok";
        }
        if (action != "finish") throw std::runtime_error("unknown extension profile request");
        if (!observer) return collect(m, *run);
        auto &factory = at<Factory>(renderer->second.get());
        return (m.version == "v2.0.0" ? render<false> : render<true>)(m, observer->client(), factory, Fields{payload});
    });
}
}

// Imported methods and packages containing their own QueryProfiler code
// use the same manager, client configuration and statement counters.
namespace duckdb {
#define EXPORT __attribute__((visibility("default")))
using ibcpp::at;
using ibcpp::String;
using ibcpp::Guard;

struct MetricInfo : ibcpp::Metrics::Descriptor {};
struct MetricsManager {
    EXPORT static MetricsManager &Get(DatabaseInstance &);
    EXPORT static MetricsManager &Get(ClientContext &);
    EXPORT void RegisterMetric(MetricInfo);
    EXPORT bool IsRegisteredMetric(const String &) const;
};
MetricsManager &MetricsManager::Get(DatabaseInstance &db) {
    return at<MetricsManager>(&ibcpp::manager(ibcpp::connection_module(&db)));
}
MetricsManager &MetricsManager::Get(ClientContext &client) { return Get(DatabaseInstance::GetDatabase(client)); }
void MetricsManager::RegisterMetric(MetricInfo info) {
    auto &mgr = at<ibcpp::Metrics>(this);
    Guard guard(mgr.lock);
    if (!ibcpp::registered(mgr, info.name)) mgr.registered.emplace_back(std::move(info));
}
bool MetricsManager::IsRegisteredMetric(const String &key) const {
    auto &mgr = at<ibcpp::Metrics>(const_cast<MetricsManager *>(this));
    Guard guard(mgr.lock);
    return ibcpp::registered(mgr, key);
}
void ExtensionLoader::RegisterMetric(MetricInfo info) { MetricsManager::Get(*db).RegisterMetric(std::move(info)); }

struct Value : ibcpp::Value {};
struct QueryProfiler {
    EXPORT static QueryProfiler &Get(ClientContext &);
    EXPORT bool IsEnabled() const;
    EXPORT bool MetricIsTracked(const String &) const;
    EXPORT void AddToMetricCounter(const String &, uint64_t);
    EXPORT void AddToMetricTiming(const String &, uint64_t);
    EXPORT void SetMetric(const String &, Value);
    EXPORT String GetQuerySQL() const;
    EXPORT bool HasRoot() const;
    ClientContext &client() const { return *at<ClientContext *>(this); }
    bool legacy() const { return ibcpp::connection_module(&DatabaseInstance::GetDatabase(client())).version == "v2.0.0"; }
    template<class F> void update(F fn) {
        if (!IsEnabled() || !at<std::atomic<bool>>(this, 8).load()) return;
        if (legacy()) {
            auto &p = at<ibcpp::Profiler<false>>(this);
            Guard guard(p.lock);
            fn(p.metrics, at<ibcpp::Gathered>(p.tree_and_metrics[1]).values);
        } else {
            auto &p = at<ibcpp::Profiler<true>>(this);
            Guard guard(p.metrics.lock);
            fn(p.metrics.maps, p.metrics.values);
        }
    }
};
QueryProfiler &QueryProfiler::Get(ClientContext &ctx) {
    return at<QueryProfiler>(at<ibcpp::Shared>(&ClientData::Get(ctx)).get());
}
bool QueryProfiler::IsEnabled() const { return at<bool>(&ClientConfig::GetConfig(client())); }
bool QueryProfiler::MetricIsTracked(const String &key) const {
    if (!IsEnabled() || !at<std::atomic<bool>>(this, 8).load()) return false;
    auto *g = at<ibcpp::Gathered *>(this, 80);
    return g && g->tracks(key);
}
void QueryProfiler::AddToMetricCounter(const String &key, uint64_t amount) {
    update([&](auto &maps, auto &) { maps.counters[key] += amount; });
}
void QueryProfiler::AddToMetricTiming(const String &key, uint64_t ns) {
    update([&](auto &maps, auto &) { maps.timings[key].duration += ns; });
}
void QueryProfiler::SetMetric(const String &key, Value v) {
    if (MetricIsTracked(key) && MetricsManager::Get(client()).IsRegisteredMetric(key))
        update([&](auto &, auto &values) { values[key] = std::move(v); });
}
String QueryProfiler::GetQuerySQL() const {
    return legacy() ? at<ibcpp::Profiler<false>>(this).query : at<ibcpp::Profiler<true>>(this).query;
}
bool QueryProfiler::HasRoot() const { return at<void *>(this, 72) != nullptr; }
#undef EXPORT
}
