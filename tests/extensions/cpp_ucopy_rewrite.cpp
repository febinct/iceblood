// Rebind a copied statement through the worker's public Binder::Bind import.
// Use independent offsets so an ABI mismatch fails before a file is opened.
#include "copy.hpp"
#include "vectors.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <optional>
#include <unistd.h>

using namespace ibcpp;
namespace {
using Node = std::unique_ptr<void, Destroy>;
using Columns = std::vector<std::string>;
using Types = std::vector<LogicalType>;
using Options = Names<std::vector<Value>>;
struct Bound {
    Node plan;
    Types types;
    Columns names;
    uint8_t set_operation = 0;
    std::vector<std::shared_ptr<void>> binders;
    std::vector<Bound> children;
    std::vector<Node> originals;
};
struct Declaration {
    virtual ~Declaration() = default;
    virtual void serialize(void *) { assert(false); }
    virtual std::unique_ptr<Declaration> clone() const { return std::make_unique<Declaration>(*this); }
    uint8_t parse = 3, kind = 29;
    char reserved[438]{};
    void (*callbacks[20])(){};
    char table[496]{};
    std::string extension = "rec";
    std::shared_ptr<void> data;
};
enum class Mode { write, builtin, bad_key, redirect, expression, nested, other_query, wrong_option, wrong_result, empty, clone };
unsigned expressions_destroyed;
struct Path {
    virtual ~Path() { ++expressions_destroyed; }
};
Mode mode;
unsigned binds;
}

extern "C" Bound bind_statement(void *, void *) asm("_ZN6duckdb6Binder4BindERNS_12SQLStatementE");

namespace {
Bound plan(void *binder, void *stmt) {
    assert(binder && at<void *>(binder, 16) && at<uint8_t>(stmt, 8) == 10);
    auto copied = at<Node (*)(const void *)>(at<void *>(stmt), 24)(stmt);
    auto *info = at<void *>(copied.get(), 120);
    assert(info && info != at<void *>(stmt, 120) && at<std::string>(info, 48) == "dispatch");
    assert(at<void *>(info, 240));
    if (mode == Mode::empty) return {};
    if (mode == Mode::redirect) at<std::string>(info, 96) += ".other";
    if (mode == Mode::expression) at<Node>(info, 88).reset(new Path);
    if (mode == Mode::other_query) at<uint8_t>(at<void *>(info, 240), 8) = 1;
    if (mode != Mode::nested) at<std::string>(info, 48) = "RECORDS";
    auto &opts = at<Options>(info, 184);
    if (mode == Mode::builtin || mode == Mode::bad_key) {
        at<std::string>(info, 48) = "CSV";
        assert(opts.at("flag").front().type.id() == 10);
        assert(opts.at("label").front().bytes() == std::string("a:\n\0", 4));
        assert(opts.at("big").front().type.id() == 14);
        assert(opts.at("fraction").front().type.id() == 21);
        assert(opts.at("exponent").front().type.id() == 23);
        if (mode == Mode::bad_key) opts["evil\nheader"] = {opts.at("flag").front()};
        return bind_statement(binder, copied.get());
    }
    auto value = opts.at("label").front();
    opts.clear();
    opts[mode == Mode::wrong_option ? "unknown" : "tag"] = {value};
    auto result = bind_statement(binder, copied.get());
    assert(result.plan && result.names == Columns{"Count"});
    auto *op = result.plan.get();
    auto *vtable = at<void *>(op);
    using Name = std::string (*)(const void *);
    assert(at<Name>(vtable, 5 * 8)(op) == "CUSTOM_OP");
    assert(at<uint64_t (*)(void *, void *)>(vtable, 9 * 8)(op, at<void *>(binder, 16)) == 1);
    at<Types>(op, 64).clear();
    at<void (*)(void *)>(vtable, 16 * 8)(op);
    assert(at<Types>(op, 64) == result.types);
    assert(at<Name>(vtable, 20 * 8)(op) == at<std::string>(info, 48));
    if (mode == Mode::clone) result.plan = at<Node (*)(const void *, void *)>(vtable, 11 * 8)(op, at<void *>(binder, 16));
    if (mode == Mode::wrong_result) result.names.clear();
    return result;
}

struct State {
    virtual ~State() = default;
    std::ofstream output;
    std::string tag;
};
using Owned = std::unique_ptr<State>;
struct Option { LogicalType type; int mode; };
void options(void *, Names<Option> **list) {
    (*list)->emplace("tag", Option{make_type(Module{}, IB_VARCHAR), 0});
}
Owned bind(void *, void *input, const Columns &names, const Types &types) {
    ++binds;
    assert(names == Columns{"id"} && types.size() == 1 && types.front().id() == 14);
    auto *info = at<void *>(input);
    assert(at<std::string>(info, 48) == "records");
    auto state = std::make_unique<State>();
    state->tag = at<Options>(info, 184).at("tag").front().bytes();
    return state;
}
Owned local(void *, State &) { return std::make_unique<State>(); }
Owned global(void *, State &, const std::string &path) {
    auto state = std::make_unique<State>();
    state->output.open(path);
    assert(state->output);
    return state;
}
void sink(void *, State &bound, State &global, State &, void *chunk) {
    auto n = at<std::optional<uint64_t>>(chunk, 24).value();
    for (size_t i = 0; i < n; ++i) {
        auto v = chunk_value(chunk, 0, i);
        global.output << bound.tag << (v.is_null ? "null" : std::to_string(v.data.lo)) << '\n';
    }
}
void combine(void *, State &, State &, State &) {}
void finish(void *, State &, State &global) { global.output.close(); }
void entry(void *loader) {
    auto &module = connection_module(at<void *>(loader));
    Declaration source, writer;
    auto set = [&](int i, auto method) { writer.callbacks[i] = reinterpret_cast<void (*)()>(method); };
    source.callbacks[0] = reinterpret_cast<void (*)()>(plan);
    set(2, bind);
    set(3, options);
    set(4, local);
    set(5, global);
    set(7, sink);
    set(8, combine);
    set(9, finish);
    assert(capture_copy(module, 29, "dispatch", &source));
    assert(capture_copy(module, 29, "records", &writer));
}
void hook(Module &m, const std::string &path) {
    auto found = std::find_if(m.functions.begin(), m.functions.end(),
                              [](auto &f) { return f->desc.kind == IB_HOOK && f->name == "copy"; });
    assert(found != m.functions.end());
    auto &fn = (*found)->desc;
    auto invoke = [&](std::string name, std::string destination, std::string options,
                      bool success) -> std::optional<std::string> {
        uint8_t present = 1, valid = 0;
        ib_string strings[] = {{name.data(), name.size()}, {destination.data(), destination.size()},
                               {options.data(), options.size()}};
        ib_vector args[] = {{IB_VARCHAR, strings, &present}, {IB_VARCHAR, strings + 1, &present},
                            {IB_VARCHAR, strings + 2, &present}};
        ib_string out{};
        ib_vector output{IB_VARCHAR, &out, &valid};
        char error[IB_ERROR_SIZE]{};
        ib_call call{};
        call.user = fn.user;
        call.error = error;
        call.count = 1;
        call.argc = 3;
        call.args = args;
        call.out = &output;
        assert(bool(fn.scalar(&call)) == success);
        if (!success) assert(*error);
        if (!valid) return {};
        std::string result(out.data, out.size);
        call.release(call.owner);
        return result;
    };
    const char *options = "\nlabel:s:613a0a00\nflag:b:false\nbig:n:5000000000\nfraction:n:-1234567890123456.001\nexponent:n:4e-2";
    mode = Mode::builtin;
    assert(!invoke("records", path, "", true));
    assert(invoke("DISPATCH", path, options, true) ==
           "csv\nbig:n:5000000000\nexponent:n:0.04\nflag:b:false\nfraction:n:-1234567890123456.001\nlabel:s:613a0a00");
    assert(!invoke("dispatch", "s3://bucket/target", options, false));
    assert(!invoke("dispatch", "-", options, false));
    assert(symlink("missing", path.c_str()) == 0);
    assert(!invoke("dispatch", path, options, false));
    assert(unlink(path.c_str()) == 0);
    for (auto input : {"\na:s:f", "\nx:s:gt", "\nflag:b:yes", "\nx:n:1e", "\nx:n:1;select 1", "\nx:n:1\nX:n:2",
                       "\nformat:s:00", "\na:q:1", "invalid", "\na:n:."})
        assert(!invoke("dispatch", path, input, false));
    mode = Mode::bad_key;
    assert(!invoke("dispatch", path, options, false));
    mode = Mode::redirect;
    assert(!invoke("dispatch", path, "\nlabel:s:", false));
    assert(!binds && !std::filesystem::exists(path));
}

void check(const std::string &version) {
    Module m;
    m.name = "copy_rewrite";
    m.version = version;
    load_catalog(m, entry);
    auto found = std::find_if(m.functions.begin(), m.functions.end(),
                              [](auto &f) { return f->desc.kind == IB_COPY && f->name == "dispatch"; });
    assert(found != m.functions.end());
    auto &fn = (*found)->desc;
    char root[] = "/tmp/cpp-rewrite-XXXXXX";
    assert(mkdtemp(root));
    auto file = std::filesystem::path(root) / "data.rec";
    ib_field field{"id", IB_BIGINT}, option{"label", IB_VARCHAR};
    uint8_t valid[] = {1, 0};
    ib_string tag{"row ", 4};
    ib_vector value{IB_VARCHAR, &tag, valid};
    ib_copy spec{file.c_str(), 0, {1, &field, 0, nullptr}, 1, &option, &value};
    char error[IB_ERROR_SIZE]{};
    void *state = nullptr;
    ib_call call{};
    call.state = &state;
    call.other = &spec;
    call.user = fn.user;
    call.error = error;
    binds = 0;
    expressions_destroyed = 0;
    hook(m, file);
    for (auto fail : {Mode::redirect, Mode::expression, Mode::nested, Mode::other_query, Mode::wrong_option,
                      Mode::wrong_result, Mode::empty, Mode::clone}) {
        mode = fail;
        assert(!fn.init(&call) && !state && !binds && std::filesystem::is_empty(root));
        if (fail == Mode::expression) assert(expressions_destroyed == 1);
        const char *reason = fail == Mode::wrong_option ? "unknown C++ COPY option" : "unsupported C++ COPY TO plan rewrite";
        assert(std::strstr(error, reason));
    }
    mode = Mode::write;
    // A local rewrite cannot select a provider-backed writer by name.
    auto writer = std::find_if(m.functions.begin(), m.functions.end(),
                               [](auto &f) { return f->desc.kind == IB_COPY && f->name == "records"; });
    assert(writer != m.functions.end() && !(*writer)->data);
    (*writer)->data = std::make_shared<int>(1);
    assert(!fn.init(&call) && !state && !binds && std::filesystem::is_empty(root));
    assert(std::strstr(error, "unsupported C++ COPY TO plan rewrite"));
    (*writer)->data.reset();
    assert(fn.init(&call) && binds == 1);
    uint64_t ids[] = {7, 0};
    ib_vector column{IB_BIGINT, ids, valid};
    call.other = nullptr;
    call.args = &column;
    call.count = 2;
    call.argc = 1;
    assert(fn.update(&call) && !std::filesystem::exists(file));
    assert(fn.finalize(&call) && fn.destroy(&call) && !state);
    std::ifstream input(file);
    assert(std::string(std::istreambuf_iterator<char>(input), {}) == "row 7\nrow null\n");
    assert(unlink(file.c_str()) == 0 && rmdir(root) == 0);
}
}

int main() {
    check("v2.0.0");
    check("v2.0.1");
}
