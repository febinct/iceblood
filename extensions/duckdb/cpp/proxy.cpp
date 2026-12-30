// Keep the emulated C++ ABI and the loaded library out of the engine process.
// One socket and one worker belong to each successful extension load.
#include "wire.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <spawn.h>
#include <stdexcept>
#include <system_error>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>

namespace ibcpp::ipc {
namespace {

std::string worker_path() {
    // A local symbol identifies this DSO even if another extension exports
    // the same Iceblood entry point. Resolve symlinks to find its companion.
    static const char anchor = 0;
    Dl_info info{};
    if (!dladdr(&anchor, &info) || !info.dli_fname)
        throw std::runtime_error("cannot locate adapter");
    std::unique_ptr<char, decltype(&std::free)> file(realpath(info.dli_fname, nullptr), std::free);
    if (!file) throw std::system_error(errno, std::generic_category(), "realpath");
    std::string path(file.get());
    path.resize(path.rfind('/') + 1);
    return path + "duckcpp-worker";
}

void check(int rc, const char *operation) {
    if (rc) throw std::system_error(rc, std::generic_category(), operation);
}

// Initial-exec TLS in a dlopened package must fit in the space reserved
// when glibc starts the worker. Keep the host environment and any explicit
// reservation unchanged. The worker can load more than one package.
struct WorkerEnvironment {
    std::vector<char *> vars;
    std::string tunables;
    WorkerEnvironment() {
        const std::string key = "GLIBC_TUNABLES=";
        for (auto p = environ; *p; ++p) {
            if (std::strncmp(*p, key.c_str(), key.size())) vars.push_back(*p);
            else if (tunables.empty()) tunables = *p + key.size();
        }
        if ((":" + tunables).find(":glibc.rtld.optional_static_tls=") == std::string::npos) {
            if (!tunables.empty()) tunables += ":";
            tunables += "glibc.rtld.optional_static_tls=32768";
        }
        tunables.insert(0, key);
        vars.push_back(tunables.data());
        vars.push_back(nullptr);
    }
};

struct SpawnActions {
    posix_spawn_file_actions_t value;
    SpawnActions() { check(posix_spawn_file_actions_init(&value), "spawn actions"); }
    ~SpawnActions() { posix_spawn_file_actions_destroy(&value); }
};

struct Proxy;
struct Function {
    Proxy *proxy;
    uint64_t index;
    int32_t invoke(Op op, ib_call &call);
};

struct Proxy {
    int fd = -1;
    pid_t pid = -1;
    std::mutex mutex;
    ib_host host{};
    Storage descriptors;
    ib_extension_with_types api{};
    std::vector<Function> functions;
    // The host supplies no width in a fetch. Validate against the cursor's
    // open schema before writing into the vector array. COPY TO has width 0.
    std::unordered_map<uint64_t, uint64_t> widths;

    void start(const char *config) {
        auto path = worker_path();
        char queries[] = "--host-queries";
        bool nested = host.query || host.catalog || host.describe || host.geometry || host.extract ||
                      host.query_params || host.describe_params || host.query_plan;
        char *argv[] = {path.data(), const_cast<char *>(config), nested ? queries : nullptr, nullptr};
        WorkerEnvironment env;
        SpawnActions actions;
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) < 0)
            throw std::system_error(errno, std::generic_category(), "socketpair");
        fd = sockets[0];
        pid_t child;
        try {
            // dup2 also clears CLOEXEC if the child end already occupies 3.
            check(posix_spawn_file_actions_adddup2(&actions.value, sockets[1], 3), "dup2");
            check(posix_spawn_file_actions_addclosefrom_np(&actions.value, 4), "closefrom");
            check(posix_spawn(&child, path.c_str(), &actions.value, nullptr, argv, env.vars.data()),
                  "spawn duckcpp-worker");
        } catch (...) {
            close(sockets[1]);
            throw;
        }
        close(sockets[1]);
        pid = child;
    }

    // EOF also shuts down a worker waiting for a partial request. Reap
    // immediately on transport failure, even if the host keeps the module.
    int disconnect() noexcept {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
        int status = 0;
        if (pid > 0) {
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            pid = -1;
        }
        return status;
    }

    void failure(char *error, const char *message) noexcept {
        int status = disconnect();
        if (WIFSIGNALED(status))
            std::snprintf(error, IB_ERROR_SIZE, "C++ extension worker terminated by signal %d: %s",
                          WTERMSIG(status), message);
        else if (WIFEXITED(status) && WEXITSTATUS(status))
            std::snprintf(error, IB_ERROR_SIZE, "C++ extension worker exited with status %d: %s",
                          WEXITSTATUS(status), message);
        else
            std::snprintf(error, IB_ERROR_SIZE, "C++ extension worker: %s", message);
    }

    ~Proxy() {
        if (pid > 0) {
            try { send_request(fd, Request{Op::Close}); }
            catch (...) {} // Closing the socket is sufficient on failure.
        }
        disconnect();
    }

    void install(const std::vector<uint64_t> &callbacks);
};

uint64_t word(const void *p) {
    uint64_t value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

int32_t Function::invoke(Op op, ib_call &call) {
    const auto &fn = proxy->api.base.functions[index];
    const bool dynamic = fn.kind == IB_TABLE && (fn.flags & IB_DYNAMIC_SCHEMA);
    const bool copy = fn.kind == IB_COPY;
    const bool resolved = fn.kind == IB_SCALAR && (fn.flags & IB_RESOLVE_SCALAR);
    const bool aggregate = fn.kind == IB_AGGREGATE && (fn.flags & IB_RESOLVE_SCALAR);
    const bool bind = (dynamic && (op == Op::Scalar || op == Op::Init)) ||
                      (resolved && op == Op::Init) || (aggregate && op == Op::Scalar);
    Request req{op, index};
    if (call.state && op != Op::Init) req.handle = word(call.state);
    if (bind || op == Op::Combine ||
        ((op == Op::Scalar || op == Op::Init) && (fn.flags & IB_CONSTANT_ARGUMENTS) && call.other))
        req.other = word(call.other);
    if (dynamic && op == Op::Init && (fn.flags & IB_SCAN_FILTERS))
        req.filters = static_cast<const ib_scan_input *>(call.other)->filters;
    req.count = call.count;
    req.argc = call.argc;
    req.args = call.args;
    if (req.argc > 64 && (fn.flags & IB_WIDE_ARGS))
        req.tail = reinterpret_cast<const ib_call_with_arguments &>(call).tail;
    if ((fn.kind == IB_SCALAR || fn.kind == IB_AGGREGATE) && (fn.flags & IB_EXPRESSION_NAMES) &&
        (op == Op::Scalar || op == Op::Init))
        req.expressions = reinterpret_cast<const ib_call_with_names &>(call).expressions;
    if (copy && op == Op::Init) req.copy = static_cast<const ib_copy *>(call.other);
    if ((fn.flags & IB_PARAMETERS) && (op == Op::Scalar || op == Op::Init || op == Op::Update))
        req.present = reinterpret_cast<const ib_call_with_types &>(call).present;
    if ((resolved && op == Op::Scalar) || (aggregate && op == Op::Finalize)) req.result = call.out->type;
    if (resolved || (aggregate && op == Op::Finalize) || (req.argc && has_any(fn))) {
        auto &extended = reinterpret_cast<const ib_call_with_types &>(call);
        req.type_count = extended.type_count;
        req.types = extended.types;
    }

    std::unique_ptr<Storage> storage;
    Message message;
    try {
        storage = std::make_unique<Storage>();
        // Destroy must still release the last handle if the host no
        // longer has a catalog, or its catalog no longer fits the frame.
        if (op != Op::Destroy) req.catalog = read_catalog(proxy->host);
        message = encode(req);
    } catch (const std::exception &e) {
        // Nothing was sent. The module and its live cursors remain usable.
        std::snprintf(call.error, IB_ERROR_SIZE, "cannot encode C++ extension request: %s", e.what());
        return 0;
    }
    Reply reply;
    transmit(proxy->fd, message);
    receive_reply(proxy->fd, reply, *storage, &proxy->host);
    if ((dynamic || copy) && op == Op::Destroy) proxy->widths.erase(req.handle);
    if (!reply.error.empty()) {
        std::snprintf(call.error, IB_ERROR_SIZE, "%s", reply.error.c_str());
        return 0;
    }
    bool opened = op == Op::Init && !resolved;
    if (opened != (reply.handle != 0) || (!bind && (reply.schema.count || reply.schema.type_count)))
        throw std::runtime_error("unexpected extension state or schema");
    if (opened) {
        uint64_t width = req.copy && req.copy->from ? req.copy->schema.count : reply.schema.count;
        if ((dynamic || copy) && !proxy->widths.emplace(reply.handle, width).second)
            throw std::runtime_error("duplicate table cursor");
        std::memcpy(call.state, &reply.handle, sizeof(reply.handle));
    }
    if (bind) {
        std::memcpy(call.out, &reply.schema, sizeof(reply.schema));
    } else if (op == Op::Scalar || (op == Op::Finalize && fn.kind == IB_AGGREGATE)) {
        copy_output(reply, call.out, 1, call.count);
    } else if (op == Op::Update && (fn.kind == IB_TABLE || copy)) {
        if (reply.count > call.count) throw std::runtime_error("table exceeded batch capacity");
        uint64_t columns = (dynamic || copy) ? proxy->widths.at(req.handle) : fn.result;
        if (copy && !columns) {
            copy_output(reply, nullptr, 0, 0);
            return 1;
        }
        copy_output(reply, call.out, columns, reply.count);
        call.count = reply.count;
    } else {
        copy_output(reply, nullptr, 0, 0);
        return 1;
    }
    call.release = [](void *p) { delete static_cast<Storage *>(p); };
    call.owner = storage.release();
    return 1;
}

// The host disallows extension dispatch during nested SQL. Reject direct
// re-entry here too, before attempting to lock a waiting proxy again.
thread_local bool in_callback = false;
struct CallbackScope {
    CallbackScope() { in_callback = true; }
    ~CallbackScope() { in_callback = false; }
};

template<Op op> int32_t callback(ib_call *call) noexcept {
    auto &fn = *static_cast<Function *>(call->user);
    auto &proxy = *fn.proxy;
    if (in_callback) {
        std::snprintf(call->error, IB_ERROR_SIZE, "recursive C++ extension callback");
        return 0;
    }
    CallbackScope scope;
    try {
        std::lock_guard<std::mutex> guard(proxy.mutex);
        if (proxy.fd < 0) {
            std::snprintf(call->error, IB_ERROR_SIZE, "C++ extension worker is no longer running");
            return 0;
        }
        try {
            return fn.invoke(op, *call);
        } catch (const std::exception &e) {
            proxy.failure(call->error, e.what());
        } catch (...) {
            proxy.failure(call->error, "unknown callback failure");
        }
    } catch (...) {
        std::snprintf(call->error, IB_ERROR_SIZE, "C++ extension worker lock failed");
    }
    return 0;
}

void Proxy::install(const std::vector<uint64_t> &callbacks) {
    api.base.user = this;
    api.base.close = [](void *p) { delete static_cast<Proxy *>(p); };
    functions.resize(api.base.count);
    for (uint64_t i = 0; i < api.base.count; ++i) {
        functions[i] = {this, i};
        auto &fn = const_cast<ib_function &>(api.base.functions[i]);
        const auto mask = callbacks.at(i);
        fn.flags &= ~uint64_t(IB_PARALLEL);
        if (parameters(fn))
            static_cast<ib_dynamic_table *>(fn.user)->user = &functions[i];
        else if (fn.kind != IB_TABLE)
            fn.user = &functions[i];
        else
            static_cast<ib_table *>(fn.user)->user = &functions[i];
        if (mask & bit(Op::Scalar)) fn.scalar = callback<Op::Scalar>;
        if (stateful(fn)) fn.state_size = sizeof(uint64_t);
        if (mask & bit(Op::Init)) fn.init = callback<Op::Init>;
        if (mask & bit(Op::Update)) fn.update = callback<Op::Update>;
        if (mask & bit(Op::Combine)) fn.combine = callback<Op::Combine>;
        if (mask & bit(Op::Finalize)) fn.finalize = callback<Op::Finalize>;
        // Even a trivial aggregate has a worker-side allocation to release.
        if (fn.kind == IB_AGGREGATE || (mask & bit(Op::Destroy))) fn.destroy = callback<Op::Destroy>;
    }
}

} // namespace
} // namespace ibcpp::ipc

static const ib_extension *init(uint64_t abi, const char *config, char error[IB_ERROR_SIZE], const ib_host *host) {
    using namespace ibcpp::ipc;
    if (abi != IB_ABI_V1 || !config || !*config) {
        std::snprintf(error, IB_ERROR_SIZE, "%s", abi != IB_ABI_V1 ? "unsupported Iceblood ABI" :
                      "expected the path to a C++ extension");
        return nullptr;
    }
    std::unique_ptr<Proxy> proxy;
    try {
        proxy = std::make_unique<Proxy>();
        if (host) {
            if (host->size < offsetof(ib_host, catalog)) throw std::runtime_error("invalid Iceblood host descriptor");
            proxy->host.size = host->size;
            proxy->host.user = host->user;
            proxy->host.query = host->query;
            if (host->size >= offsetof(ib_host, describe)) proxy->host.catalog = host->catalog;
            if (host->size >= offsetof(ib_host, describe) + sizeof(host->describe))
                proxy->host.describe = host->describe;
            if (host->size >= offsetof(ib_host, geometry) + sizeof(host->geometry))
                proxy->host.geometry = host->geometry;
            if (host->size >= offsetof(ib_host, extract) + sizeof(host->extract))
                proxy->host.extract = host->extract;
            if (host->size >= offsetof(ib_host, query_params) + sizeof(host->query_params))
                proxy->host.query_params = host->query_params;
            if (host->size >= offsetof(ib_host, describe_params) + sizeof(host->describe_params))
                proxy->host.describe_params = host->describe_params;
            if (host->size >= offsetof(ib_host, describe_plan) + sizeof(host->describe_plan)) {
                proxy->host.query_plan = host->query_plan;
                proxy->host.describe_plan = host->describe_plan;
            }
        }
        proxy->start(config);
        std::string message;
        std::vector<uint64_t> callbacks;
        receive_load(proxy->fd, message, proxy->api, callbacks, proxy->descriptors, &proxy->host);
        if (!message.empty()) {
            std::snprintf(error, IB_ERROR_SIZE, "%s", message.c_str());
            return nullptr;
        }
        proxy->install(callbacks);
        return &proxy.release()->api.base;
    } catch (const std::exception &e) {
        if (proxy) proxy->failure(error, e.what());
        else std::snprintf(error, IB_ERROR_SIZE, "C++ extension worker: %s", e.what());
    } catch (...) {
        std::snprintf(error, IB_ERROR_SIZE, "unknown C++ extension worker failure");
    }
    return nullptr;
}

extern "C" __attribute__((visibility("default")))
const ib_extension *iceblood_extension_init_host_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE],
                                                   const ib_host *host) {
    return init(abi, config, error, host);
}

extern "C" __attribute__((visibility("default")))
const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]) {
    return init(abi, config, error, nullptr);
}
