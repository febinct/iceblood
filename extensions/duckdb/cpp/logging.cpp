#include "logging.hpp"
#include "aliases.hpp"
#include "catalog.hpp"
#include "client_services.hpp"
#include "config_services.hpp"
#include "context.hpp"
#include <algorithm>
#include <chrono>
#include <deque>
#include <unordered_set>

namespace duckdb {
struct LogType {
    std::string name;
    uint8_t level;
    bool structured;
    ibcpp::LogicalType type;
};
}

namespace ibcpp {
using duckdb::LogType;
struct LogConfig {
    bool enabled = false;
    uint8_t mode = 0, level = 30;
    std::string storage = "memory";
    std::unordered_set<std::string> include, exclude;

    bool accepts(const char *type, uint8_t severity) const {
        if (!enabled || severity < level || !type) return false;
        if (mode == 1) return !exclude.count(type);
        if (mode == 2) return include.count(type);
        return mode == 0;
    }
};

namespace {
using String = std::string;
using Shared = std::shared_ptr<void>;
using Owned = std::unique_ptr<void, Destroy>;
using Guard = std::lock_guard<std::mutex>;
constexpr size_t limit = 1 << 20;

String quote(const String &text) {
    // Log strings can originate outside SQL. Never return malformed JSON
    // or invalid VARCHAR bytes to the host.
    if (text.size() > limit) throw std::runtime_error("extension log text exceeds 1 MiB");
    for (size_t i = 0; i < text.size(); ++i) {
        unsigned char c = text[i];
        if (c < 128) continue;
        size_t n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        unsigned char next = text[i + 1];
        if (c < 0xc2 || c > 0xf4 || i + n >= text.size() ||
            (c == 0xe0 && next < 0xa0) || (c == 0xed && next >= 0xa0) ||
            (c == 0xf0 && next < 0x90) || (c == 0xf4 && next >= 0x90))
            throw std::runtime_error("invalid extension log UTF-8");
        while (n--)
            if ((text[++i] & 0xc0) != 0x80) throw std::runtime_error("invalid extension log UTF-8");
    }
    constexpr char digits[] = "0123456789abcdef";
    String out = "\"";
    for (unsigned char c : text) {
        if (c < 32) {
            out += "\\u00";
            out += digits[c >> 4];
            out += digits[c & 15];
        } else {
            if (c == '"' || c == '\\') out += '\\';
            out += char(c);
        }
    }
    return out + '"';
}

template<class Entries> String array(const Entries &entries) {
    String out = "[";
    for (const auto &entry : entries) {
        if (out.size() > 1) out += ',';
        out += entry;
    }
    return out + ']';
}

struct LogContext {
    uint64_t id;
    uint8_t scope;
    std::optional<uint64_t> thread, connection, transaction, query;
};
static_assert(sizeof(LogContext) == 80);

// The 2.0.0 LogStorage and 2.0.1 LogSink slots coincide. Never spill
// extension messages or send them to stdout/stderr. Retain a bounded
// window of complete JSON entries for the owning worker's SQL session.
struct Memory {
    std::mutex lock;
    size_t bytes = 0;
    std::deque<String> entries;

    [[noreturn]] static void unsupported() { throw std::runtime_error("unsupported extension log sink operation"); }
    virtual ~Memory() = default;
    virtual String name() { return "memory"; }
    virtual void write(int64_t micros, uint8_t level, const String &type, const String &message,
                       const LogContext &context) {
        auto entry = "{\"timestamp_us\":" + std::to_string(micros) + ",\"context_id\":" + std::to_string(context.id) +
                     ",\"scope\":" + std::to_string(context.scope) + ",\"level\":" + std::to_string(level) +
                     ",\"type\":" + quote(type) + ",\"message\":" + quote(message) + "}";
        if (entry.size() > limit) throw std::runtime_error("extension log entry exceeds 1 MiB");
        Guard guard(lock);
        while (bytes + entry.size() > limit || entries.size() >= 1024) {
            bytes -= entries.front().size();
            entries.pop_front();
        }
        entries.emplace_back(std::move(entry));
        bytes += entries.back().size();
    }
    virtual void write_chunk(void *, void *) { unsupported(); }
    virtual void flush_all() {}
    virtual void flush(uint8_t) {}
    virtual void truncate() { Guard guard(lock); entries.clear(); bytes = 0; }
    virtual bool enabled(uint8_t table) { return table == 0; } // denormalized
    virtual bool can_scan(uint8_t) { return false; }
    virtual Owned make_scan(uint8_t) const { unsupported(); }
    virtual bool scan(void *, void *) const { unsupported(); }
    virtual void start(void *) const { unsupported(); }
    virtual std::optional<uint64_t> count(uint8_t) const { return {}; }
    virtual Owned replace(void *, void *, uint8_t) { return {}; }
    virtual void configure(void *, const Names<Value> &options) { if (!options.empty()) unsupported(); }

    String read() { Guard guard(lock); return array(entries); }
};

template<class Method> Method slot(void *p, size_t index) {
    if (!p) throw std::runtime_error("missing extension log sink");
    return at<Method>(at<void *>(p), index * sizeof(void *));
}

// Serialize sink callbacks separately from the registry. A sink calling
// back into its own logger must fail instead of waiting for itself.
struct Dispatch {
    std::unique_lock<std::mutex> guard;
    static inline thread_local bool active = false;
    explicit Dispatch(std::mutex &lock) : guard(lock, std::defer_lock) {
        if (active) throw std::runtime_error("recursive extension log sink callback");
        guard.lock();
        active = true;
    }
    ~Dispatch() { active = false; }
};

// Statically linked packages insert directly into these case-insensitive
// maps. Only the fields after registered_log_types belong to the adapter.
struct Logs {
    std::mutex lock;
    LogConfig config;
    Shared logger, sink;
    void *db;
    uint64_t next = 0;
    Names<Shared> sinks;
    Names<std::unique_ptr<LogType>> types;
    std::shared_ptr<Memory> memory = std::make_shared<Memory>();
    std::weak_ptr<Logs> self;
    std::mutex dispatch;

    Shared selected() { Guard guard(lock); return sink; }
    void notify(size_t index) {
        Dispatch serial(dispatch);
        auto target = selected();
        slot<void (*)(void *)>(target.get(), index)(target.get());
    }
    void select(const String &value) {
        Dispatch serial(dispatch);
        auto key = type_key(value);
        Shared old, target;
        {
            Guard guard(lock);
            if (key == "memory") target = memory;
            else if (auto found = sinks.find(key); found != sinks.end()) target = found->second;
            if (!target) throw std::runtime_error("unknown extension log sink");
            if (target == sink) return;
            old = sink;
        }
        // An extension sink can inspect the manager in FlushAll. Leave
        // the previous destination installed if that callback fails.
        slot<void (*)(void *)>(old.get(), 5)(old.get());
        Guard guard(lock);
        sink = std::move(target);
        config.storage = std::move(key);
    }
    String control(const String &action, const String &value) {
        if (action != "sink" && action != "enable" && !value.empty())
            throw std::runtime_error("unexpected extension logging argument");
        if (action == "read") return memory->read();
        if (action == "sink") select(value);
        else if (action == "flush" || action == "clear") notify(action == "flush" ? 5 : 7);
        else {
            Guard guard(lock);
            if (action == "types" || action == "sinks") {
                std::vector<String> result;
                if (action == "types") {
                    for (const auto &entry : types) result.push_back(quote(entry.first));
                } else {
                    result.push_back(quote("memory"));
                    for (const auto &entry : sinks)
                        if (type_key(entry.first) != "memory") result.push_back(quote(entry.first));
                }
                std::sort(result.begin(), result.end());
                return array(result);
            }
            if (action == "enable") {
                LogConfig next;
                next.storage = config.storage;
                next.enabled = true;
                next.level = 10;
                if (!value.empty()) {
                    auto found = types.find(value);
                    if (found == types.end() || !found->second) throw std::runtime_error("unknown extension log type");
                    next.mode = 2;
                    next.include.insert(found->second->name);
                    next.level = found->second->level;
                }
                config = std::move(next);
            } else if (action == "disable") config.enabled = false;
            else throw std::runtime_error("unknown extension logging action");
        }
        return "ok";
    }
};
static_assert(sizeof(LogType) == 48 && sizeof(LogConfig) == 152);
static_assert(offsetof(Logs, logger) == 200 && offsetof(Logs, sinks) == 248 && offsetof(Logs, types) == 304);

Logs *logs(Module &m) {
    return m.db ? at<Logs *>(m.db, m.version == "v2.0.0" ? 1824 : 1880) : nullptr;
}

struct Logger {
    Logs *manager;
    std::weak_ptr<Logs> owner;
    LogContext context{};
    std::weak_ptr<void> client;
    bool legacy;

    Logger(Logs *m, uint8_t scope, const Shared &client, bool legacy)
        : manager(m), client(client), legacy(legacy) {
        context.scope = scope;
        if (m) {
            owner = m->self;
            Guard guard(m->lock);
            context.id = m->next++;
        }
    }
    virtual ~Logger() = default;
    virtual bool enabled(const char *type, uint8_t level) {
        auto m = owner.lock();
        if (!m) return false;
        Guard guard(m->lock);
        return m->config.accepts(type, level);
    }
    virtual void flush() { if (auto m = owner.lock()) m->notify(5); }
    virtual bool thread_safe() { return true; }
    virtual bool configurable() { return true; }
    virtual void configure(const LogConfig &settings) {
        // Package setters call UpdateLogConfig while holding the manager lock.
        // All adapter loggers already observe that manager's current config.
        auto m = owner.lock();
        if (!m || &settings == &m->config) return;
        Guard guard(m->lock);
        m->config = settings;
    }
    virtual const LogConfig &config() const {
        if (owner.expired()) throw std::runtime_error("expired extension logger");
        return manager->config;
    }
    virtual void write(const char *type, uint8_t level, const char *message) {
        auto m = owner.lock();
        if (!m || !message) return;
        Dispatch serial(m->dispatch);
        Shared target;
        {
            Guard guard(m->lock);
            if (!m->config.accepts(type, level)) return;
            target = m->sink;
        }
        auto source = context;
        if (auto c = client.lock()) source.connection = at<uint64_t>(c.get(), legacy ? 792 : 816);
        using namespace std::chrono;
        auto now = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
        using Write = void (*)(void *, int64_t, uint8_t, const String &, const String &, const LogContext &);
        slot<Write>(target.get(), 3)(target.get(), now, level, type, message, source);
    }
};

int32_t control(ib_call *call) {
    return guarded(call, [&] {
        auto &manager = *logs(*at<Function>(call->user).module);
        if (call->argc != 2 || !call->args || !call->out || call->args[0].type != IB_VARCHAR ||
            call->args[1].type != IB_VARCHAR || call->out->type != IB_VARCHAR)
            throw std::runtime_error("invalid extension logging call");
        using Results = std::vector<String>;
        auto replies = std::make_unique<Results>(call->count);
        size_t bytes = 0;
        for (size_t i = 0; i < call->count; ++i) {
            call->out->valid[i] = 0;
            if (!call->args[0].valid[i] || !call->args[1].valid[i]) continue;
            auto arg = [&](size_t column) {
                const auto &s = static_cast<const ib_string *>(call->args[column].data)[i];
                if (s.size > 4095 || (s.size && !s.data)) throw std::runtime_error("invalid extension log argument");
                return String(s.data ? s.data : "", s.size);
            };
            auto &result = replies->at(i);
            result = manager.control(type_key(arg(0)), arg(1));
            bytes += result.size();
            if (bytes > (8u << 20)) throw std::runtime_error("extension log response exceeds 8 MiB");
            static_cast<ib_string *>(call->out->data)[i] = {result.data(), result.size()};
            call->out->valid[i] = 1;
        }
        call->owner = replies.release();
        call->release = [](void *p) { delete static_cast<Results *>(p); };
    });
}
}

Shared make_logging(Module &m) {
    auto owner = std::make_shared<Logs>();
    owner->db = m.db;
    owner->self = owner;
    owner->sink = owner->memory;
    owner->logger = std::make_shared<Logger>(owner.get(), 10, Shared{}, m.version == "v2.0.0");
    return owner;
}

Shared make_logger(Module &m, bool thread, const Shared &client) {
    return std::make_shared<Logger>(m.files ? logs(m) : nullptr, thread ? 30 : 20, client, m.version == "v2.0.0");
}

void *database_logger(Module &m) {
    auto *manager = logs(m);
    return manager ? manager->logger.get() : nullptr;
}

void publish_logging(Module &m) {
    auto &manager = *logs(m);
    Guard guard(manager.lock);
    if (manager.types.empty() && manager.sinks.empty()) return;
    if (manager.sinks.count("memory")) m.skip(m.name, "reserved extension log sink name: memory");
    String name = "iceblood_" + type_key(m.name) + "_logging";
    for (const auto &f : m.functions)
        if (IdentifierEqual{}(f->name, name)) return m.skip(name, "extension logging name already registered");
    for (const auto &d : m.descriptors)
        if (d.name && IdentifierEqual{}(d.name, name)) return m.skip(name, "extension logging name already registered");
    auto fn = std::make_unique<Function>();
    fn->module = &m;
    fn->name = name;
    fn->args = {IB_VARCHAR, IB_VARCHAR};
    fn->desc.kind = IB_SCALAR;
    fn->desc.flags = IB_VOLATILE;
    fn->desc.result = IB_VARCHAR;
    fn->desc.scalar = control;
    m.add(std::move(fn));
}
}

// Packages that import the logging API must share the same registrations,
// ownership transfers and virtual calls as packages with their own manager.
namespace duckdb {
#define EXPORT __attribute__((visibility("default")))
using ibcpp::at;
using ibcpp::Guard;
using ibcpp::Shared;
using ibcpp::String;
struct ThreadContext;
struct ExecutionContext;
struct FileOpener;
struct LogSink;
struct LogStorage;
struct string_t;
enum class LogLevel : uint8_t;
template<class T, bool = true> struct shared_ptr { std::shared_ptr<T> value; };
template<class T, class D = std::default_delete<T>, bool = true> struct unique_ptr { std::unique_ptr<T, D> value; };

struct Logger {
    EXPORT static Logger &Get(const DatabaseInstance &);
    EXPORT static Logger &Get(const ClientContext &);
    EXPORT static Logger &Get(const ThreadContext &);
    EXPORT static Logger &Get(const ExecutionContext &);
    EXPORT static Logger &Get(const FileOpener &);
    EXPORT static Logger &Get(const shared_ptr<Logger> &);
    EXPORT void WriteLog(const char *, LogLevel, const char *);
    EXPORT void WriteLog(const char *, LogLevel, const String &);
    EXPORT void WriteLog(const char *, LogLevel, const string_t &);
};

struct LogManager {
    EXPORT static LogManager &Get(ClientContext &);
    EXPORT void RegisterLogType(unique_ptr<LogType>);
    EXPORT const LogType *LookupLogType(const String &);
    EXPORT bool RegisterLogSink(const String &, shared_ptr<LogSink> &);
    EXPORT bool RegisterLogStorage(const String &, shared_ptr<LogStorage> &);
    EXPORT Logger &GlobalLogger();
    EXPORT Shared GlobalLoggerReference();
    EXPORT Shared GetLogSink();
    EXPORT Shared GetLogStorage();
    EXPORT void SetEnableLogging(bool);
    EXPORT void SetLogLevel(LogLevel);
    EXPORT void SetLogSink(DatabaseInstance &, const String &);
    EXPORT void SetLogStorage(DatabaseInstance &, const String &);
    EXPORT ibcpp::LogConfig GetConfig();
    EXPORT void Flush();
    EXPORT void TruncateLogSink();
    EXPORT void TruncateLogStorage();

    ibcpp::Logs &state() { return at<ibcpp::Logs>(this); }
    template<class T> bool add(const String &name, shared_ptr<T> &sink) {
        auto &s = state();
        Guard guard(s.lock);
        if (name.empty() || !sink.value || ibcpp::type_key(name) == "memory" || s.sinks.count(name)) return false;
        s.sinks.emplace(name, std::move(sink.value));
        return true;
    }
};

LogManager &DatabaseInstance::GetLogManager() const {
    return at<LogManager>(ibcpp::logs(ibcpp::connection_module(const_cast<DatabaseInstance *>(this))));
}
LogManager &LogManager::Get(ClientContext &client) {
    return DatabaseInstance::GetDatabase(client).GetLogManager();
}
void LogManager::RegisterLogType(unique_ptr<LogType> type) {
    auto &s = state();
    Guard guard(s.lock);
    if (!type.value || s.types.count(type.value->name)) throw std::runtime_error("invalid or duplicate extension log type");
    s.types.emplace(type.value->name, std::move(type.value));
}
const LogType *LogManager::LookupLogType(const String &name) {
    auto &s = state();
    Guard guard(s.lock);
    auto it = s.types.find(name);
    return it == s.types.end() ? nullptr : it->second.get();
}
bool LogManager::RegisterLogSink(const String &name, shared_ptr<LogSink> &sink) { return add(name, sink); }
bool LogManager::RegisterLogStorage(const String &name, shared_ptr<LogStorage> &sink) { return add(name, sink); }
Logger &LogManager::GlobalLogger() { return at<Logger>(state().logger.get()); }
Shared LogManager::GlobalLoggerReference() { return state().logger; }
Shared LogManager::GetLogSink() { return state().selected(); }
Shared LogManager::GetLogStorage() { return state().selected(); }
void LogManager::SetEnableLogging(bool enabled) { Guard guard(state().lock); state().config.enabled = enabled; }
void LogManager::SetLogLevel(LogLevel level) { Guard guard(state().lock); state().config.level = uint8_t(level); }
void LogManager::SetLogSink(DatabaseInstance &, const String &name) { state().select(name); }
void LogManager::SetLogStorage(DatabaseInstance &, const String &name) { state().select(name); }
ibcpp::LogConfig LogManager::GetConfig() { Guard guard(state().lock); return state().config; }
void LogManager::Flush() { state().notify(5); }
void LogManager::TruncateLogSink() { state().notify(7); }
void LogManager::TruncateLogStorage() { state().notify(7); }

Logger &Logger::Get(const DatabaseInstance &db) { return db.GetLogManager().GlobalLogger(); }
Logger &Logger::Get(const ClientContext &client) {
    auto &m = ibcpp::connection_module(at<Shared>(&client, 16).get());
    return at<Logger>(ibcpp::client_logger(m, &client));
}
Logger &Logger::Get(const ThreadContext &thread) { return *at<Logger *>(&thread, 104); }
Logger &Logger::Get(const ExecutionContext &ctx) { return Get(*at<ThreadContext *>(&ctx, 8)); }
Logger &Logger::Get(const FileOpener &opener) {
    using Get = Logger &(*)(const FileOpener &);
    return at<Get>(at<void *>(&opener), 7 * sizeof(void *))(opener);
}
Logger &Logger::Get(const shared_ptr<Logger> &logger) {
    if (!logger.value) throw std::runtime_error("missing extension logger");
    return *logger.value;
}
void Logger::WriteLog(const char *type, LogLevel level, const char *message) {
    using Write = void (*)(Logger *, const char *, LogLevel, const char *);
    ibcpp::slot<Write>(this, 8)(this, type, level, message);
}
void Logger::WriteLog(const char *type, LogLevel level, const String &message) {
    WriteLog(type, level, message.c_str());
}
void Logger::WriteLog(const char *type, LogLevel level, const string_t &message) {
    auto size = at<uint32_t>(&message);
    auto data = size <= 12 ? &at<char>(&message, 4) : at<const char *>(&message, 8);
    if (!data || size > ibcpp::limit) throw std::runtime_error("invalid extension log string");
    WriteLog(type, level, String(data, size));
}
#undef EXPORT
}
