// Exercise both package ABIs through the exported methods and the native
// SQL descriptor. The sink is extension-owned and may reject a flush.
#include "catalog.hpp"
#include "client_services.hpp"
#include "context.hpp"
#include "types.hpp"
#include <algorithm>
#include <cassert>
#include <optional>

namespace duckdb {
enum class LogLevel : uint8_t { debug = 20, info = 30, warning = 40 };
struct LogType {
    std::string name;
    uint8_t level;
    bool structured;
    ibcpp::LogicalType type;
};
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
template<class T, class D = std::default_delete<T>, bool = true> struct unique_ptr { std::unique_ptr<T, D> value; };
struct ExecutionContext;
struct Logger {
    static Logger &Get(const ClientContext &);
    static Logger &Get(const DatabaseInstance &);
    static Logger &Get(const ExecutionContext &);
    void WriteLog(const char *, LogLevel, const char *);
    void WriteLog(const char *, LogLevel, const std::string &);
};
struct LogStorage;
struct LogSink;
struct LogManager {
    void RegisterLogType(unique_ptr<LogType>);
    const LogType *LookupLogType(const std::string &);
    bool RegisterLogSink(const std::string &, shared_ptr<LogSink> &);
    bool RegisterLogStorage(const std::string &, shared_ptr<LogStorage> &);
    std::shared_ptr<void> GlobalLoggerReference();
};
}

namespace {
using namespace ibcpp;
using namespace duckdb;

struct Source {
    uint64_t id;
    uint8_t scope;
    std::optional<uint64_t> thread, connection, transaction, query;
};
struct Sink {
    std::string message;
    uint64_t connection = 0;
    int flushed = 0;
    bool reject = false;

    virtual ~Sink() = default;
    virtual std::string name() { return "Observer"; }
    virtual void write(int64_t timestamp, uint8_t level, const std::string &type, const std::string &text,
                       const Source &source) {
        assert(timestamp > 0 && level == 30 && type == "Event" && source.scope == 20);
        connection = source.connection.value();
        message = text;
    }
    virtual void batch(void *, void *) { assert(false); }
    virtual void flush() {
        if (reject) throw std::runtime_error("flush rejected");
        ++flushed;
    }
    virtual void flush_one(uint8_t) { assert(false); }
    virtual void truncate() { message.clear(); }
};

std::weak_ptr<Sink> observer;

void install(void *loader) {
    auto &db = *at<DatabaseInstance *>(loader);
    auto &m = connection_module(&db);
    auto &logs = db.GetLogManager();
    auto type = [&] {
        auto t = std::make_unique<LogType>();
        t->name = "Event";
        t->level = 30;
        t->type = make_type(m, IB_VARCHAR);
        logs.RegisterLogType({std::move(t)});
    };
    type();
    auto *entry = logs.LookupLogType("EVENT");
    assert(entry && entry->name == "Event" && entry->type.id() == 25);
    try {
        type();
        assert(false);
    } catch (const std::runtime_error &) {}
    assert(logs.LookupLogType("event") == entry);
    auto obj = std::make_shared<Sink>();
    observer = obj;
    if (m.version == "v2.0.0") {
        shared_ptr<LogStorage> sink{std::shared_ptr<LogStorage>(obj, reinterpret_cast<LogStorage *>(obj.get()))};
        assert(logs.RegisterLogStorage("Observer", sink) && !sink.value);
    } else {
        shared_ptr<LogSink> sink{std::shared_ptr<LogSink>(obj, reinterpret_cast<LogSink *>(obj.get()))};
        assert(logs.RegisterLogSink("Observer", sink) && !sink.value);
        sink.value = std::shared_ptr<LogSink>(obj, reinterpret_cast<LogSink *>(obj.get()));
        assert(!logs.RegisterLogSink("OBSERVER", sink) && sink.value);
    }
    // A statically linked copy of the package sees the same map.
    assert(at<Names<std::shared_ptr<void>>>(&logs, 248).at("OBSERVER").get() == obj.get());
}

std::string control(Module &m, const std::string &action, const std::string &value = "", const char *error = nullptr) {
    auto found = std::find_if(m.functions.begin(), m.functions.end(), [&](const auto &fn) {
        return fn->name == "iceblood_" + m.name + "_logging";
    });
    assert(found != m.functions.end());
    auto &fn = (*found)->desc;
    assert(fn.kind == IB_SCALAR && (fn.flags & IB_VOLATILE));
    ib_string a{action.data(), action.size()}, v{value.data(), value.size()}, result{};
    uint8_t valid = 1, returned = 0;
    ib_vector args[] = {{IB_VARCHAR, &a, &valid}, {IB_VARCHAR, &v, &valid}};
    ib_vector out{IB_VARCHAR, &result, &returned};
    char buffer[IB_ERROR_SIZE]{};
    ib_call call{1, 2, args, &out, nullptr, nullptr, fn.user, buffer, nullptr, nullptr};
    auto ok = fn.scalar(&call);
    if (error) {
        assert(!ok && !std::strcmp(buffer, error));
        return {};
    }
    assert(ok && returned && call.release);
    std::string text(result.data, result.size);
    call.release(call.owner);
    return text;
}

bool enabled(Logger &log, const char *type = "Event", LogLevel level = LogLevel::info) {
    using ShouldLog = bool (*)(Logger *, const char *, LogLevel);
    return at<ShouldLog>(at<void *>(&log), 2 * sizeof(void *))(&log, type, level);
}

void check(const char *version) {
    std::shared_ptr<void> retained;
    {
        Module m;
        m.name = "demo";
        m.version = version;
        load_catalog(m, install);
        auto &db = at<DatabaseInstance>(m.db);
        retained = db.GetLogManager().GlobalLoggerReference();
        auto &global = Logger::Get(db);
        Context c(m);
        auto &client = Logger::Get(at<ClientContext>(c.client()));
        auto &thread = Logger::Get(at<ExecutionContext>(c.execution()));
        assert(&global == retained.get() && !enabled(global) && !enabled(client) && !enabled(thread));
        client.WriteLog("Event", LogLevel::info, "disabled");
        assert(control(m, "read") == "[]");
        assert(control(m, "types") == "[\"Event\"]");
        assert(control(m, "sinks") == "[\"Observer\",\"memory\"]");
        control(m, "enable", "missing", "unknown extension log type");
        assert(!enabled(global));
        assert(control(m, "enable", "event") == "ok");
        assert(enabled(global) && enabled(client) && enabled(thread));
        assert(!enabled(client, "Other") && !enabled(thread, "Event", LogLevel::debug));
        global.WriteLog("Other", LogLevel::warning, "excluded");
        global.WriteLog("Event", LogLevel::info, std::string("quote \"\n"));
        thread.WriteLog("Event", LogLevel::warning, "thread");
        auto text = control(m, "read");
        assert(text.find("excluded") == text.npos && text.find("quote \\\"\\u000a") != text.npos);
        assert(text.find("\"scope\":30,\"level\":40") != text.npos);
        control(m, "clear");
        assert(control(m, "read") == "[]");
        control(m, "sink", "observer");
        auto sink = observer.lock();
        assert(sink);
        control(m, "sink", "missing", "unknown extension log sink");
        sink->reject = true;
        control(m, "sink", "memory", "flush rejected");
        sink->reject = false;
        client.WriteLog("Event", LogLevel::info, "delivered");
        assert(sink->message == "delivered" && sink->connection == connection_id(m, c.client()));
        assert(control(m, "read") == "[]");
        control(m, "flush");
        assert(sink->flushed == 1);
        control(m, "clear");
        assert(sink->message.empty());
        control(m, "disable");
        assert(!enabled(client));
        client.WriteLog("Event", LogLevel::info, "disabled");
        assert(sink->message.empty());
        control(m, "sink", "memory");
        assert(sink->flushed == 2);
        control(m, "enable");
        assert(enabled(client, "Other", LogLevel::debug));
        global.WriteLog("Event", LogLevel::info, "evicted");
        for (int i = 0; i < 1024; ++i) global.WriteLog("Event", LogLevel::info, "new");
        text = control(m, "read");
        assert(text.find("evicted") == text.npos && text.find("new") != text.npos);
        Module other;
        other.name = "other";
        other.version = version;
        load_catalog(other, [](void *) {});
        assert(!enabled(Logger::Get(at<DatabaseInstance>(other.db))));
        for (const auto &fn : other.functions) assert(fn->name != "iceblood_other_logging");
    }
    assert(observer.expired() && !enabled(at<Logger>(retained.get())));
}
}

int main() {
    check("v2.0.0");
    check("v2.0.1");
}
