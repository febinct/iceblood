// One process per C++ package group. No callback or extension pointer crosses
// the socket. The parent refers to registered functions by index and live
// aggregate states and cursors by handle.
#include "abi.hpp"
#include "config_services.hpp"
#include "wire.hpp"

#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unistd.h>

namespace ibcpp::ipc {
namespace {

constexpr int channel = 3;

void *callback_user(const ib_function &fn) {
    if (parameters(fn)) return static_cast<const ib_dynamic_table *>(fn.user)->user;
    if (fn.kind != IB_TABLE) return fn.user;
    return static_cast<const ib_table *>(fn.user)->user;
}

struct Frame {
    char error[IB_ERROR_SIZE]{};
    std::vector<ib_nested_type> input_types;
    ib_scan_input scan{};
    ib_call_with_arguments wide{};
    ib_call_with_names &named = wide.base;
    ib_call_with_types &extended = named.base;
    ib_call &call = extended.base;

    Frame() { call.error = error; }
    ~Frame() {
        if (call.release) call.release(call.owner);
    }

    void run(ib_callback callback) {
        if (!callback) throw std::runtime_error("missing extension callback");
        if (callback(&call) != 1) {
            error[sizeof(error) - 1] = 0;
            throw std::runtime_error(*error ? error : "extension callback failed without a message");
        }
    }
};

struct State {
    const ib_function &fn;
    std::unique_ptr<void, decltype(&std::free)> data;
    std::vector<ib_field> columns;
    bool initialized = false;
    bool copy_from = false;

    explicit State(const ib_function &fn) : fn(fn), data(std::calloc(1, fn.state_size), std::free) {
        static_assert(alignof(std::max_align_t) >= 16);
        if (!data) throw std::bad_alloc();
    }

    ~State() {
        if (!initialized || !fn.destroy) return;
        Frame frame;
        frame.call.state = data.get();
        frame.call.user = callback_user(fn);
        fn.destroy(&frame.call);
    }

    // Names and nested metadata may be freed at the end of init. Fetch only
    // needs the slot type for each column, in the cursor's own registry.
    void remember(const ib_field *fields, uint64_t count) {
        if (!fields || !count || count > 1024) throw std::runtime_error("invalid table column count");
        columns.reserve(count);
        for (uint64_t i = 0; i < count; ++i) columns.push_back({nullptr, fields[i].type & ~IB_ALIASED_FIELD});
    }
};

// Destruct in reverse order. The release hook may borrow the output schema,
// argument vectors or a partially initialized state, even on error.
struct Invocation {
    Storage storage;
    Request request;
    std::unique_ptr<State> created;
    Reply reply;
    Frame frame;
};

class Worker {
    const ib_extension &module;
    std::unordered_map<uint64_t, std::unique_ptr<State>> states;
    uint64_t next = 1;

    State &lookup(const ib_function &fn, uint64_t handle) {
        auto it = states.find(handle);
        if (it == states.end() || &it->second->fn != &fn) throw std::runtime_error("invalid extension state");
        return *it->second;
    }

    void dispatch(Invocation &invocation) {
        auto &[storage, r, created, reply, frame] = invocation;
        if (r.index >= module.count) throw std::runtime_error("invalid extension function index");
        const auto &fn = module.functions[r.index];
        const bool table = fn.kind == IB_TABLE;
        const bool constants = (fn.flags & IB_CONSTANT_ARGUMENTS) &&
                               ((fn.kind == IB_SCALAR && r.op == Op::Scalar) ||
                                (fn.kind == IB_AGGREGATE && r.op == Op::Init));
        const bool resolve = (fn.flags & IB_RESOLVE_SCALAR) &&
                             ((fn.kind == IB_SCALAR && r.op == Op::Init) ||
                              (fn.kind == IB_AGGREGATE && r.op == Op::Scalar));
        const bool bind = resolve || (table && (fn.flags & IB_DYNAMIC_SCHEMA) && (r.op == Op::Scalar || r.op == Op::Init));
        validate_arguments(r, fn, module);
        frame.extended.type_count = r.type_count;
        frame.extended.types = r.types;
        frame.extended.present = r.present;
        frame.named.expressions = r.expressions;
        frame.wide.tail = r.tail;
        // C dependencies have their own registered prefix. Present any
        // extra group types as supplemental types before the call's own,
        // preserving indices in ANY arguments and resolved scalar results.
        const auto &owner = *static_cast<const Module *>(module.user);
        if (r.index < owner.dependency_types.size() &&
            ((fn.flags & IB_RESOLVE_SCALAR) || (r.argc && has_any(fn)))) {
            auto prefix = owner.dependency_types[r.index];
            if (prefix < owner.shapes.size()) {
                auto &types = frame.input_types;
                types.assign(owner.shapes.begin() + prefix, owner.shapes.end());
                if (r.type_count) types.insert(types.end(), r.types, r.types + r.type_count);
                frame.extended.type_count = types.size();
                frame.extended.types = types.data();
            }
        }

        const bool one = resolve || (constants && r.op == Op::Init) ||
                         (table && (r.op == Op::Init || r.op == Op::Scalar)) ||
                         (fn.kind == IB_AGGREGATE && r.op == Op::Finalize);
        const bool batch = (r.op == Op::Scalar && !bind) || r.op == Op::Update;
        if ((!batch && r.count != (one ? 1U : 0U)) || (table && batch && !r.count))
            throw std::runtime_error("invalid extension row count");

        auto &call = frame.call;
        call.user = callback_user(fn);
        call.argc = r.argc;
        call.args = r.args;
        call.count = r.count;
        if ((constants || resolve) && r.argc < 64 && (r.other >> r.argc))
            throw std::runtime_error("invalid constant argument mask");
        if (constants || bind) call.other = &r.other;
        if (table && r.op == Op::Init && (fn.flags & IB_SCAN_FILTERS)) {
            frame.scan = {r.other, r.filters};
            call.other = &frame.scan;
        }
        if (bind) call.out = reinterpret_cast<ib_vector *>(&reply.schema);

        ib_callback callback = nullptr;
        switch (r.op) {
        case Op::Scalar:
            if (!bind && stateful(fn)) throw std::runtime_error("invalid scalar request");
            callback = fn.scalar;
            break;
        case Op::Init:
            if (resolve) {
                if (r.handle) throw std::runtime_error("invalid scalar resolve request");
                callback = fn.init;
                break;
            }
            if (!stateful(fn) || r.handle || !next) throw std::runtime_error("invalid extension state initialization");
            created = std::make_unique<State>(fn);
            call.state = created->data.get();
            if (r.copy) {
                created->remember(r.copy->schema.columns, r.copy->schema.count);
                created->copy_from = r.copy->from;
                call.other = r.copy;
            }
            callback = fn.init;
            break;
        case Op::Update: {
            auto &state = lookup(fn, r.handle);
            call.state = state.data.get();
            if (table || state.copy_from) {
                if (r.argc) throw std::runtime_error("unexpected input columns for scan");
                reply.columns = state.columns.size();
                call.out = storage.allocate(state.columns.data(), reply.columns, r.count);
            } else if (fn.kind == IB_COPY) {
                if (r.argc != state.columns.size()) throw std::runtime_error("COPY column count mismatch");
                for (size_t i = 0; i < r.argc; ++i)
                    if (state.columns[i].type != r.args[i].type) throw std::runtime_error("COPY column type mismatch");
            }
            callback = fn.update;
            break;
        }
        case Op::Combine:
            call.state = lookup(fn, r.handle).data.get();
            call.other = lookup(fn, r.other).data.get();
            callback = fn.combine;
            break;
        case Op::Finalize:
            call.state = lookup(fn, r.handle).data.get();
            callback = fn.finalize;
            break;
        case Op::Destroy:
            lookup(fn, r.handle);
            states.erase(r.handle);
            return;
        default:
            throw std::runtime_error("invalid extension operation");
        }
        if ((r.op == Op::Scalar && !bind) || (fn.kind == IB_AGGREGATE && r.op == Op::Finalize)) {
            reply.columns = 1;
            call.out = storage.allocate(r.result ? r.result : fn.result, r.count);
        }
        auto *out = call.out;
        std::vector<ib_vector> original;
        if (reply.columns) original.assign(out, out + reply.columns);
        frame.run(callback);
        if (created) created->initialized = true;
        if (call.out != out) throw std::runtime_error("extension replaced its output");
        if (r.op == Op::Update && reply.columns) {
            if (call.count > r.count) throw std::runtime_error("extension table returned more rows than capacity");
        } else if (call.count != r.count) {
            throw std::runtime_error("extension changed its row count");
        }
        for (size_t i = 0; i < original.size(); ++i) {
            if (out[i].type != original[i].type || out[i].data != original[i].data || out[i].valid != original[i].valid)
                throw std::runtime_error("extension replaced its output vector");
        }
        if (reply.columns) {
            reply.count = call.count;
            reply.out = out;
        }
        if (created) {
            if (bind) created->remember(reply.schema.columns, reply.schema.count);
            else if (table) created->remember(static_cast<const ib_table *>(fn.user)->columns, fn.result);
            reply.handle = next;
        }
    }

public:
    explicit Worker(const ib_extension &module) : module(module) {}

    void serve(int query_fd) {
        while (true) {
            Message message;
            {
                std::optional<QueryScope> scope;
                Invocation call;
                if (!receive_request(channel, call.request, call.storage) || call.request.op == Op::Close) return;
                scope.emplace(query_fd, call.request.catalog);
                try {
                    const auto before = private_query_attempts();
                    dispatch(call);
                    if (private_query_attempts() != before)
                        throw std::runtime_error("private DuckDB query execution is unsupported");
                    message = encode(call.reply);
                    // Keep a failed open inside Invocation. A release hook
                    // can borrow the state even if the reply cannot be sent.
                    if (call.created) {
                        states.try_emplace(next).first->second = std::move(call.created);
                        ++next;
                    }
                } catch (const std::exception &e) {
                    Reply failure;
                    failure.error = *e.what() ? e.what() : "extension callback failed";
                    if (failure.error.size() >= IB_ERROR_SIZE) failure.error.resize(IB_ERROR_SIZE - 1);
                    message = encode(failure);
                }
                // Release borrowed results before acknowledging the call. If
                // a destructor fails, report the failure on this request.
            }
            transmit(channel, message);
        }
    }
};

void unload(const ib_extension *module) {
    if (module->close) module->close(module->user);
}

} // namespace
} // namespace ibcpp::ipc

int main(int argc, char **argv) {
    using namespace ibcpp::ipc;
    const bool queries = argc == 3 && !std::strcmp(argv[2], "--host-queries");
    if ((!queries && argc != 2) || fcntl(channel, F_SETFD, FD_CLOEXEC) < 0) return 1;
    const int query_fd = queries ? channel : -1;
    try {
        char error[IB_ERROR_SIZE]{};
        std::unique_ptr<const ib_extension, decltype(&unload)> module(nullptr, unload);
        {
            QueryScope scope(query_fd);
            module.reset(iceblood_extension_init_v1(IB_ABI_V1, argv[1], error));
        }
        if (!module) {
            error[sizeof(error) - 1] = 0;
            send_load(channel, *error ? error : "C++ extension initialization failed", nullptr);
            return 1;
        }
        send_load(channel, {}, module.get());
        Worker(*module).serve(query_fd);
        return 0;
    } catch (...) {
        // A failed transport cannot carry a second error. The parent reports
        // an unexpected worker exit and closes its end of the socket.
        return 1;
    }
}
