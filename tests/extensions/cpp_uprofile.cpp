// Both patch releases, via the native hook and the package entry points.
#include "client_services.hpp"
#include "connection.hpp"
#include "context.hpp"
#include "profiling.hpp"
#include <cassert>
#include <functional>
#include <optional>

namespace duckdb {
struct MetricInfo : ibcpp::Metrics::Descriptor {};
struct QueryProfiler {
    static QueryProfiler &Get(ClientContext &);
    bool IsEnabled() const;
    bool MetricIsTracked(const std::string &) const;
    void AddToMetricCounter(const std::string &, uint64_t);
    void AddToMetricTiming(const std::string &, uint64_t);
    std::string GetQuerySQL() const;
    bool HasRoot() const;
};
struct DBConfig {
    static DBConfig &GetConfig(DatabaseInstance &);
};
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
struct Sink {
    virtual ~Sink() = default;
    virtual void write(const std::string &, int) = 0;
};
struct Renderer {
    virtual ~Renderer() = default;
    virtual void stream() { assert(false); }
    virtual void finish() = 0;
    virtual void single() { assert(false); }
    virtual void print() { assert(false); }
    virtual void configure() { assert(false); }
    virtual void raw() { assert(false); }
    virtual void render() { assert(false); }
    virtual void profile(QueryProfiler &, Sink &) = 0;
};
struct ProfilerExtension {
    std::function<std::unique_ptr<Renderer>(ClientContext &)> create;
    static void Register(DBConfig &, const std::string &, shared_ptr<ProfilerExtension>);
};
}

namespace {
using namespace duckdb;
using namespace ibcpp;
using String = std::string;

size_t finished, destroyed, measured;
bool legacy;
struct Report : Renderer {
    ClientContext &client;
    explicit Report(ClientContext &client) : client(client) {}
    ~Report() override { ++destroyed; }
    void finish() override { ++finished; }
    void profile(QueryProfiler &profiler, Sink &sink) override {
        assert(&profiler == &QueryProfiler::Get(client));
        assert(profiler.IsEnabled() && profiler.HasRoot());
        auto root = at<void *>(&profiler, 72);
        assert(at<String>(root, 8) == "RESULT_COLLECTOR" && at<uint8_t>(root, 40) == 78);
        auto &kids = at<std::vector<void *>>(root, legacy ? 200 : 216);
        assert(kids.size() == 1 && at<String>(kids[0], 8) == "TABLE_SCAN");
        assert(at<uint64_t>(kids[0], 56) == 17 && at<double>(kids[0], 48) == 0.125);
        sink.write(profiler.GetQuerySQL(), 0);
        sink.write(" rows=" + std::to_string(at<uint64_t>(root, 56)), 0);
    }
};

void install(void *entry) {
    auto &loader = at<ExtensionLoader>(entry);
    auto &config = DBConfig::GetConfig(*loader.db);
    loader.RegisterMetric({{"records", "uint64", "Read", "records"}});
    loader.RegisterMetric({{"records", "uint64", "Duplicate", "records"}});
    loader.RegisterMetric({{"scan.read", "double", "Read", "seconds"}});
    auto p = std::make_shared<ProfilerExtension>();
    p->create = [](ClientContext &ctx) { return std::make_unique<Report>(ctx); };
    ProfilerExtension::Register(config, "Report", {std::move(p)});
}

String fields(std::initializer_list<String> parts) {
    String s;
    for (auto &part : parts) {
        if (&part != parts.begin()) s += '\0';
        s += part;
    }
    return s;
}

std::optional<String> hook(Module &m, String action, String key = {}, String payload = {}, String error = {}) {
    for (auto &item : m.functions) {
        if (item->desc.kind != IB_HOOK || item->name != "profile") continue;
        auto &fn = item->desc;
        ib_string a{action.data(), action.size()}, b{key.data(), key.size()}, c{payload.data(), payload.size()}, reply{};
        uint8_t valid = 1, returned = 0;
        ib_vector args[] = {{IB_VARCHAR, &a, &valid}, {IB_VARCHAR, &b, &valid}, {IB_VARCHAR, &c, &valid}};
        ib_vector out{IB_VARCHAR, &reply, &returned};
        char buffer[IB_ERROR_SIZE]{};
        ib_call call{1, 3, args, &out, nullptr, nullptr, fn.user, buffer, nullptr, nullptr};
        auto ok = fn.scalar(&call);
        if (!error.empty()) {
            assert(!ok && error == buffer);
            return {};
        }
        if (!ok) throw std::runtime_error(action + " " + key + ": " + buffer);
        if (!returned) return {};
        String text(reply.data, reply.size);
        call.release(call.owner);
        return text;
    }
    throw std::runtime_error("missing profile hook");
}

struct ScanInput { ClientContext *client; void *bind, *local, *global, *metrics; };
void scan(ScanInput &input) {
    assert(input.bind && !input.local && !input.global && input.metrics);
    auto &profiler = QueryProfiler::Get(*input.client);
    assert(profiler.IsEnabled() && profiler.MetricIsTracked("records"));
    assert(!profiler.MetricIsTracked("something_else"));
    auto rows = *static_cast<uint64_t *>(input.bind);
    auto &extra = at<std::vector<std::pair<String, String>>>(input.metrics, legacy ? 104 : 120);
    extra.emplace_back("Records", std::to_string(rows));
    profiler.AddToMetricCounter("records", rows);
    profiler.AddToMetricTiming("scan.read", 100);
    profiler.AddToMetricCounter("unregistered", 42);
    ++measured;
}

void check(const char *version) {
    Module m;
    m.version = version;
    m.name = "fixture";
    legacy = m.version == "v2.0.0";
    measured = finished = destroyed = 0;
    load_catalog(m, install);
    assert(!hook(m, "find", "missing"));
    assert(hook(m, "find", "REPORT") == "ok");
    struct Callbacks { void *methods[12]; void (*measure)(ScanInput &); } callbacks{{}, scan};
    auto run_scan = [&] {
        Context ctx(m);
        uint64_t rows = 17;
        profile_scan(ctx.client(), &callbacks, &rows, nullptr, nullptr, "scan");
    };
    run_scan();
    assert(measured == 0);
    auto patterns = fields({"", "records", "scan.*"});
    assert(hook(m, "begin", "", patterns) == "ok");
    run_scan();
    run_scan();
    assert(measured == 2);
    assert(hook(m, "finish") == fields({"scan", "@1", "Records", "s17", "scan", "@1", "Records", "s17",
                                        "records", "u34", "scan.read", "n200"}));
    assert(hook(m, "begin", "", patterns) == "ok");
    run_scan();
    assert(hook(m, "abort") == "ok");
    assert(hook(m, "begin", "", patterns) == "ok");
    assert(hook(m, "finish") == "");
    auto query = fields({"select 17", "*"});
    assert(hook(m, "begin", "report", query) == "ok");
    assert(profile_context(m));
    hook(m, "finish", "report", "bad", "invalid extension profile number");
    assert(!profile_context(m));
    assert(hook(m, "begin", "report", query) == "ok");
    auto tree = fields({"250000000", "2", "query.total_time", "0.25", "query.total_intermediate_rows", "17",
                        "RESULT_COLLECTOR", "17", "0", "0", "0", "1",
                        "TABLE_SCAN", "17", "0.125", "1", "19", "1", "2", "4096", "1", "Step", "scan", "0"});
    assert(hook(m, "finish", "report", tree) == "select 17 rows=17");
    assert(finished == 1 && destroyed == 1);
    run_scan();
    assert(measured == 3);
}
}
int main() {
    check("v2.0.0");
    check("v2.0.1");
}
