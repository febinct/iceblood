// A package with a regular COPY writer and a bind-time choice of scan.
// Keep the fixture's ABI offsets independent of the adapter's declarations.
#include "catalog.hpp"
#include "context.hpp"
#include "types.hpp"
#include "vectors.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <unistd.h>

using namespace ibcpp;
namespace {
using Columns = std::vector<std::string>;
using Types = std::vector<LogicalType>;
using Options = Names<std::vector<Value>>;
int live, combines, finishes, locals;
bool reject, reject_finish, patch;
enum class Failure { none, init, local, cancel, prepare, flush, pipeline, combine_query, query, publish };
int dual_mode;
Failure failure;
std::vector<uint64_t> batches;
namespace fs = std::filesystem;
std::string opened;
std::string contents(const fs::path &file) {
    std::ifstream input(file);
    assert(input);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

struct State {
    State() { ++live; }
    virtual ~State() { --live; }
    std::string path;
    std::fstream file;
    std::vector<std::string> pending;
    const void *op = nullptr;
};
using Owned = std::unique_ptr<State>;
struct Option { LogicalType type; int mode; };
struct Registration {
    virtual ~Registration() = default;
    virtual void serialize(void *) { assert(false); }
    virtual std::unique_ptr<Registration> copy() const { return std::make_unique<Registration>(*this); }
    uint8_t parse = 3, kind = 29, conflict = 0;
    char rest[253]{};
    Columns path{"main", "records"};
    std::string blank;
    char base[128]{};
    void (*callbacks[20])(){};
    char table[496]{};
    std::string extension = "rec";
    std::shared_ptr<int> token = std::make_shared<int>(42);
};

void check_info(void *info, bool from) {
    assert(at<uint8_t>(info, 8) == 2 && at<bool>(info, 40) == from);
    auto &format = at<std::string>(info, 48);
    assert((format == "records" || (!from && (format == "batched" || format == "dual"))) && !at<bool>(info, 80));
    const auto &opts = at<Options>(info, 184);
    assert(opts.at("tag").at(0).bytes() == "input");
}

void list_options(void *, Names<Option> **options) {
    Module m;
    (*options)->emplace("TAG", Option{make_type(m, IB_VARCHAR), 2});
}

using Expressions = std::vector<std::unique_ptr<void, Destroy>>;
Expressions select_columns(void *input) {
    auto &cols = at<Expressions>(input, 16);
    assert(cols.size() == 2 && at<std::string>(cols[1].get(), 16) == "payload");
    Expressions out;
    out.push_back(std::move(cols[1]));
    return out;
}

Owned bind(void *, void *input, const Columns &names, const Types &types) {
    auto *info = at<void *>(input);
    check_info(info, false);
    assert(*at<std::shared_ptr<int>>(input, 8) == 42 && at<std::string>(input, 24) == "rec");
    assert(names == Columns{"payload"} && types.size() == 1 && types[0].id() == 25);
    auto state = std::make_unique<State>();
    state->path = at<std::string>(info, 96);
    return state;
}
Owned global(void *, State &bind, const std::string &path) {
    assert(path == bind.path && !fs::exists(path));
    opened = path;
    auto state = std::make_unique<State>();
    state->path = path;
    state->file.open(path, std::ios::out);
    assert(state->file);
    return state;
}
Owned local(void *, State &) {
    ++locals;
    return std::make_unique<State>();
}
void write_rows(void *, State &, State &, State &local, void *chunk) {
    if (reject) throw std::runtime_error("rejected batch");
    auto n = at<std::optional<uint64_t>>(chunk, 24).value();
    for (size_t i = 0; i < n; ++i) {
        auto value = chunk_value(chunk, 0, i);
        local.pending.push_back(value.is_null ? "<NULL>" : value.bytes());
    }
}
void swallowed_query(void *client) {
    using Shared = std::shared_ptr<void>;
    using Event = void (*)(void *, void *);
    auto *db = at<Shared>(client, 16).get();
    auto *callbacks = at<void *>(db, patch ? 1656 : 1600);
    auto registry = at<Shared>(callbacks, 48);
    auto *guard = at<std::vector<Shared>>(registry.get(), 232).at(0).get();
    Context connection(connection_module(db), Context::Role::bind);
    auto nested = connection.client();
    at<Event>(at<void *>(guard), 16)(guard, nested);
    auto *states = at<void *>(nested, patch ? 80 : 56);
    auto *state = at<std::unordered_map<std::string, Shared>>(states, 48).begin()->second.get();
    try {
        at<Event>(at<void *>(state), 16)(state, nested);
        assert(false);
    } catch (const std::runtime_error &e) {
        assert(std::strstr(e.what(), "private DuckDB query"));
    }
    at<Event>(at<void *>(guard), 24)(guard, nested);
}

void combine(void *execution, State &, State &global, State &local) {
    ++combines;
    for (auto &s : local.pending) global.file << s << '\n';
    if (failure == Failure::combine_query) swallowed_query(at<void *>(execution));
}
std::optional<uint64_t> regular_target(void *, State &) {
    if (failure == Failure::combine_query) return 3;
    return {};
}

void finish(void *client, State &, State &global) {
    assert(global.op && at<std::string>(global.op, at<uint8_t>(global.op, 40) == 16 ? 984 : 1032) == global.path);
    ++finishes;
    global.file << "<END>\n";
    global.file.close();
    if (failure == Failure::query) swallowed_query(client);
    if (failure == Failure::publish) std::ofstream(global.path + ".extra") << "sidecar";
    if (reject_finish) throw std::runtime_error("rejected finalize");
}

void check_methods(const void *op, bool batch) {
    auto methods = at<void *>(op);
    auto flag = [&](size_t i) { return at<bool (*)(const void *)>(methods, 8 * i)(op); };
    assert(flag(27) && flag(44)); // is source and sink
    assert(flag(45) == (batch || at<bool>(op, 1120)));
    assert(flag(47) == !batch);
    if (failure == Failure::pipeline)
        at<void (*)(const void *, void *, void *)>(methods, 49 * 8)(op, nullptr, nullptr);
}

void check_operator(State &global, const void *op) {
    check_methods(op, false);
    assert(!global.op && at<uint8_t>(op, 40) == 15);
    assert(at<Columns>(op, 984) == Columns{"payload"});
    assert(at<Types>(op, 1008).at(0).id() == 25);
    assert(at<std::string>(op, 1032) == global.path);
    if (patch) assert(at<Columns>(op, 1200).empty() && at<Types>(op, 1224).empty());
    assert(!at<bool>(op, 1121) && at<std::vector<uint64_t>>(op, patch ? 1256 : 1200).empty());
    global.op = op;
}
void batch_operator(State &global, const void *op) {
    check_methods(op, true);
    assert(!global.op && at<uint8_t>(op, 40) == 16);
    assert(at<std::string>(op, 984) == global.path);
    assert(at<std::optional<uint64_t>>(op, patch ? 1080 : 1024) == 3);
    if (patch) assert(at<Columns>(op, 1024).empty() && at<Types>(op, 1048).empty());
    if (failure == Failure::init) throw std::runtime_error("operator refused");
    global.op = op;
}
int batch_mode(bool ordered, bool indexes) {
    assert(ordered && indexes);
    return 2;
}
Owned batch_local(void *, State &) {
    if (failure == Failure::local) throw std::runtime_error("local refused");
    return std::make_unique<State>();
}
int regular_mode(bool ordered, bool) {
    assert(ordered);
    return dual_mode;
}
Owned legacy_local(void *, State &) { throw std::runtime_error("unexpected legacy local"); }
void legacy_sink(void *, State &, State &, State &, void *) { throw std::runtime_error("unexpected sink"); }
void legacy_combine(void *, State &, State &, State &) { throw std::runtime_error("unexpected combine"); }
std::optional<uint64_t> desired(void *, State &) { return 3; }

Owned prepare(void *, State &, State &global, void **collection) {
    assert(global.op && *collection);
    if (at<uint8_t>(global.op, 40) == 15) assert(at<bool>(global.op, 1120) == bool(dual_mode));
    auto &schema = at<Types>(*collection, 16);
    assert(schema.size() == 1 && schema[0].id() == 25);
    auto n = at<uint64_t>(*collection, 40);
    auto segment = *at<void **>(*collection, 48);
    assert(at<uint8_t>(at<void *>(segment)) == 1 && at<uint64_t>(segment, 56) == n);
    auto chunk = at<const char *>(segment, 64), end = at<const char *>(segment, 72);
    auto vectors = at<const char *>(segment, 88);
    auto state = std::make_unique<State>();
    for (; chunk < end; chunk += patch ? 128 : 104) {
        auto count = at<uint16_t>(chunk, patch ? 104 : 80);
        auto page = vectors + 56 * at<std::vector<uint64_t>>(chunk).at(0);
        assert(at<uint16_t>(page, 8) == count);
        auto lanes = at<const char *>(page);
        auto bits = at<uint64_t>(lanes, 2048 * 16);
        for (size_t i = 0; i < count; ++i) {
            auto value = lanes + 16 * i;
            auto size = at<uint32_t>(value);
            state->pending.emplace_back((bits >> i & 1)
                ? std::string(size <= 12 ? value + 4 : at<const char *>(value, 8), size) : "<NULL>");
        }
    }
    assert(state->pending.size() == n);
    auto heap = at<void *>(segment, 136);
    uint64_t expected_bytes = 0, used = 0;
    for (auto &s : state->pending) if (s.size() > 12) expected_bytes += s.size();
    for (auto block = at<void *>(heap, 16); block; block = at<void *>(block, 40))
        used += at<uint64_t>(block, 24);
    assert(used == expected_bytes && used == at<uint64_t>(heap, 64));
    batches.push_back(n);
    if (failure == Failure::prepare) return {};
    return state;
}
void flush(void *, State &, State &global, State &batch) {
    assert(live == (at<uint8_t>(global.op, 40) == 16 ? 4 : 3));
    for (auto &s : batch.pending) global.file << s << '\n';
    if (failure == Failure::flush) throw std::runtime_error("flush refused");
}

void scan(void *, void *input, void *chunk) {
    auto &state = *at<State *>(input);
    auto *column = at<void *>(chunk);
    size_t n = 0;
    std::string s;
    while (std::getline(state.file, s) && s != "<END>") {
        Value v{at<LogicalType>(column)};
        if (s != "<NULL>") v.set_bytes(s);
        set_vector_value(column, n++, v);
    }
    at<std::optional<uint64_t>>(chunk, 24) = n;
}
Owned read_rows(void *, void *input, Columns &names, Types &types) {
    auto *info = at<void *>(input);
    check_info(info, true);
    assert(names == Columns{"payload"} && types.size() == 1 && types[0].id() == 25);
    auto &callback = at<decltype(&scan)>(at<void *>(input, 8), 216);
    assert(!callback);
    callback = scan;
    auto state = std::make_unique<State>();
    state->file.open(at<std::string>(info, 96), std::ios::in);
    assert(state->file);
    return state;
}

// A package populates both Arrow indexes and retains type data until
// database teardown. Neither key carries a cached hash in the package ABI.
using Metadata = std::array<std::string, 4>;
using ArrowKey = std::pair<std::string, uint8_t>;
struct ArrowRegistration {
    void *schema = nullptr, *type = nullptr;
    Metadata metadata;
    std::shared_ptr<void> data;
};
struct ArrowHash {
    size_t operator()(const Metadata &md) const noexcept {
        if (md[0] == "geoarrow.wkb") return UINT64_C(3160150403026635739);
        return std::hash<std::string>{}(md[0]);
    }
    size_t operator()(const ArrowKey &key) const noexcept {
        if (key.second == 60) return UINT64_C(14005978183522990695);
        return key.second;
    }
};
std::weak_ptr<void> arrow_data;
void register_arrow(void *db, bool patch) {
    auto *registry = at<void *>(db, patch ? 1624 : 1568);
    assert(registry && arrow_data.expired());
    auto &types = at<std::unordered_map<ArrowKey, std::vector<Metadata>, ArrowHash>>(registry, 104);
    auto &entries = at<std::unordered_map<Metadata, ArrowRegistration, ArrowHash>>(registry, 48);
    auto &geometry = entries.at(types.at({"", 60}).at(0));
    assert(geometry.metadata[0] == "geoarrow.wkb" && geometry.metadata[3] == "z");
    assert(logical_id(&at<LogicalType>(geometry.data.get(), 16)) == 60);
    assert(at<LogicalType>(geometry.data.get(), 24) == make_type(Module{}, IB_BLOB));
    assert(types[ArrowKey()].empty());
    auto &md = types[{"records", 25}].emplace_back(Metadata{"records", "", "", "u"});
    auto &entry = entries[md];
    entry.data = std::make_shared<int>(1);
    entry.metadata = md;
    arrow_data = entry.data;
}

struct Transaction { uint64_t fields[5]; };
struct Lookup { uint8_t kind; Columns path; };
void entry(void *loader) {
    auto *db = at<void *>(loader);
    patch = connection_module(db).version == "v2.0.1";
    register_arrow(db, patch);
    auto *manager = at<void *>(db, patch ? 1712 : 1656);
    auto *catalog = at<void *>(at<void *>(manager, 8), 392);
    using Find = void *(*)(void *, Transaction, const Lookup &, uint8_t);
    auto *schema = at<Find>(at<void *>(catalog), 9 * 8)(catalog, {}, {2, {"main"}}, 0);
    using Create = void *(*)(void *, Transaction, Registration &);
    auto create = at<Create>(at<void *>(schema), (patch ? 27 : 26) * 8);
    Registration r;
    assert(reinterpret_cast<char *>(r.callbacks) - reinterpret_cast<char *>(&r) == 448);
    auto set = [&](size_t i, auto f) { r.callbacks[i] = reinterpret_cast<void (*)()>(f); };
    set(1, select_columns);
    set(2, bind);
    set(3, list_options);
    set(4, local);
    set(5, global);
    set(7, write_rows);
    set(8, combine);
    set(9, finish);
    set(11, check_operator);
    set(16, regular_target);
    set(19, read_rows);
    create(schema, {}, r);
    auto builtin = r;
    builtin.path.back() = "parquet";
    create(schema, {}, builtin);
    // A write-only declaration must not open a file without both
    // callbacks to flush local and global state.
    for (auto slot : {8, 9}) {
        auto incomplete = r;
        incomplete.path.back() = slot == 8 ? "no_combine" : "no_finalize";
        incomplete.callbacks[slot] = nullptr;
        incomplete.callbacks[19] = nullptr;
        create(schema, {}, incomplete);
    }
    auto batch = r;
    batch.path.back() = "batched";
    for (auto i : {7, 8, 19}) batch.callbacks[i] = nullptr;
    batch.callbacks[4] = reinterpret_cast<void (*)()>(batch_local);
    batch.callbacks[10] = reinterpret_cast<void (*)()>(batch_mode);
    batch.callbacks[11] = reinterpret_cast<void (*)()>(batch_operator);
    batch.callbacks[13] = reinterpret_cast<void (*)()>(prepare);
    batch.callbacks[14] = reinterpret_cast<void (*)()>(flush);
    batch.callbacks[16] = reinterpret_cast<void (*)()>(desired);
    create(schema, {}, batch);
    auto dual = batch;
    dual.path.back() = "dual";
    dual.callbacks[4] = reinterpret_cast<void (*)()>(legacy_local);
    dual.callbacks[7] = reinterpret_cast<void (*)()>(legacy_sink);
    dual.callbacks[8] = reinterpret_cast<void (*)()>(legacy_combine);
    dual.callbacks[10] = reinterpret_cast<void (*)()>(regular_mode);
    dual.callbacks[11] = reinterpret_cast<void (*)()>(check_operator);
    create(schema, {}, dual);
    for (auto i : {13, 14}) {
        auto incomplete = batch;
        incomplete.path.back() = i == 13 ? "no_prepare" : "no_flush";
        incomplete.callbacks[i] = nullptr;
        create(schema, {}, incomplete);
    }
    r.conflict = 1;
    r.path.back() = "RECORDS";
    r.callbacks[2] = nullptr;
    create(schema, {}, r);
}

void check(const char *version) {
    Module m;
    m.name = "copy_fixture";
    m.version = version;
    load_catalog(m, entry);
    assert(!arrow_data.expired());
    auto found = std::find_if(m.functions.begin(), m.functions.end(), [](auto &f) {
        return f->desc.kind == IB_COPY && f->name == "records";
    });
    assert(found != m.functions.end());
    assert(std::count_if(m.functions.begin(), m.functions.end(),
                         [](auto &fn) { return fn->desc.kind == IB_COPY; }) == 4);
    assert(std::any_of(m.functions.begin(), m.functions.end(), [](auto &fn) {
        return fn->desc.kind == IB_COPY && fn->name == "parquet" &&
               !std::strcmp(fn->desc.name, "copy_fixture:parquet") && fn->desc.flags == IB_REGISTRATION_OWNER;
    }));
    const auto &f = (*found)->desc;
    assert(f.state_size == sizeof(void *) && f.flags == IB_REGISTRATION_OWNER && !f.result && !f.argc);
    assert(!std::strcmp(f.name, "copy_fixture:records"));
    // Unrelated providers must treat a MIINT placeholder literally.
    char root[] = "/tmp/cpp-copy-{ORIENTATION}-XXXXXX";
    assert(mkdtemp(root));
    auto destination = fs::path(root) / "my file.part.rec";
    auto path = destination.c_str();
    std::ofstream(destination) << "original";
    fs::permissions(destination, fs::perms::owner_read | fs::perms::owner_write);
    void *state = nullptr;
    char error[IB_ERROR_SIZE]{};
    ib_call call{};
    call.user = f.user;
    call.state = &state;
    call.error = error;
    ib_field fields[] = {{"id", IB_BIGINT}, {"payload", IB_VARCHAR}};
    ib_field option{"tag", IB_VARCHAR};
    uint8_t yes = 1;
    ib_string value{"input", 5};
    ib_vector arg{IB_VARCHAR, &value, &yes};
    ib_copy spec{path, 0, {2, fields, 0, nullptr}, 1, &option, &arg};
    call.other = &spec;
    // Even a failed finalizer which closed the staged file cannot publish.
    // Exercise both creation and replacement, and check the exact basename.
    for (bool replace : {true, false}) {
        if (!replace) assert(unlink(path) == 0);
        for (bool cancel : {true, false}) {
            reject_finish = true;
            assert(f.init(&call));
            auto temporary = fs::path(opened);
            assert(temporary.filename() == destination.filename() && temporary.parent_path().parent_path() == root);
            assert(fs::exists(temporary));
            if (!cancel) assert(!f.finalize(&call) && std::strstr(error, "rejected finalize"));
            assert(f.destroy(&call) && !live && !state);
            assert(!fs::exists(temporary.parent_path()));
            if (replace) assert(contents(destination) == "original");
            else assert(fs::is_empty(root));
        }
    }
    reject_finish = false;
    spec.path = "s3://example/test.rec";
    assert(!f.init(&call) && !state && !live && fs::is_empty(root));
    std::ofstream(destination) << "original";
    fs::permissions(destination, fs::perms::owner_read | fs::perms::owner_write);
    auto link = fs::path(root) / "link.rec";
    fs::create_symlink(destination, link);
    spec.path = link.c_str();
    assert(!f.init(&call) && !state && !live && fs::is_symlink(link));
    assert(unlink(link.c_str()) == 0);
    spec.path = path;
    failure = Failure::pipeline;
    assert(!f.init(&call) && !state && !live && std::strstr(error, "unsupported C++ COPY physical operator"));
    for (auto fail : {Failure::query, Failure::publish}) {
        failure = fail;
        assert(f.init(&call));
        assert(!f.finalize(&call));
        assert(std::strstr(error, fail == Failure::query ? "private DuckDB query" : "multi-file"));
        assert(!f.finalize(&call) && std::strstr(error, "already failed"));
        assert(f.destroy(&call) && !live && !state && contents(path) == "original");
        assert(!fs::exists(fs::path(opened).parent_path()));
    }
    // Leave one row pending so combine runs during finalize, after the
    // ordinary update guard. The writer must never reach its finalizer.
    failure = Failure::combine_query;
    locals = combines = finishes = 0;
    {
        assert(f.init(&call));
        call.other = nullptr;
        uint64_t id = 1;
        ib_vector args[] = {{IB_BIGINT, &id, &yes}, arg};
        call.args = args;
        call.argc = 2;
        call.count = 1;
        assert(f.update(&call) && locals == 1 && !combines);
        assert(!f.finalize(&call) && std::strstr(error, "private DuckDB query"));
        assert(combines == 1 && !finishes);
        assert(f.destroy(&call) && !live && !state && contents(path) == "original");
        assert(!fs::exists(fs::path(opened).parent_path()));
        call.other = &spec;
        call.args = nullptr;
        call.argc = call.count = 0;
    }
    failure = Failure::none;
    locals = combines = finishes = 0;
    for (bool fail : {true, false}) {
        reject = fail;
        assert(f.init(&call) && live == 2);
        assert(contents(destination) == "original");
        call.other = nullptr;
        uint8_t valid[] = {1, 0};
        uint64_t ids[] = {1, 2};
        ib_string text[] = {{"a long text value", 17}, {}};
        ib_vector args[] = {{IB_BIGINT, ids, valid}, {IB_VARCHAR, text, valid}};
        call.count = call.argc = 2;
        call.args = args;
        if (fail) {
            assert(!f.update(&call) && std::strstr(error, "rejected batch"));
            assert(!f.finalize(&call) && std::strstr(error, "already failed"));
            assert(!combines && !finishes && locals == 1);
        } else {
            assert(f.update(&call) && live == 2);
            call.count = 1;
            text[0] = {"last", 4};
            assert(f.update(&call) && live == 2);
            assert(f.finalize(&call) && combines == 2 && locals == 3 && finishes == 1);
        }
        assert(f.destroy(&call) && !live && !state);
        if (fail) assert(contents(destination) == "original");
        assert(!fs::exists(fs::path(opened).parent_path()));
        call.other = &spec;
        call.args = nullptr;
        call.argc = call.count = 0;
    }
    assert(contents(path) == "a long text value\n<NULL>\nlast\n<END>\n");
    assert((fs::status(path).permissions() & fs::perms::others_read) == fs::perms::none);
    spec.from = 1;
    spec.schema = {1, fields + 1, 0, nullptr};
    option.name = "other";
    assert(!f.init(&call) && !state && !live && std::strstr(error, "unknown C++ COPY option"));
    option.name = "tag";
    for (bool cancel : {true, false}) {
        call.other = &spec;
        assert(f.init(&call) && live == 1);
        call.other = nullptr;
        uint8_t valid[2]{};
        ib_string strings[2]{};
        ib_vector output{IB_VARCHAR, strings, valid};
        call.out = &output;
        auto fetch = [&](uint64_t expected, const char *first) {
            call.count = 2;
            assert(f.update(&call) && call.count == expected);
            if (first) assert(valid[0] && std::string(strings[0].data, strings[0].size) == first);
            if (call.release) call.release(call.owner);
            call.release = nullptr;
            call.owner = nullptr;
        };
        fetch(2, "a long text value");
        assert(!valid[1]);
        if (!cancel) {
            fetch(1, "last");
            fetch(0, nullptr);
            assert(f.finalize(&call));
        }
        assert(f.destroy(&call) && !live && !state && finishes == 1);
        call.out = nullptr;
    }
    // A successful zero-row export still opens and finalizes a file.
    assert(unlink(path) == 0);
    spec.from = 0;
    spec.schema = {2, fields, 0, nullptr};
    call.other = &spec;
    assert(f.init(&call) && live == 2);
    call.other = nullptr;
    assert(f.finalize(&call) && combines == 2 && locals == 3 && finishes == 2);
    assert(f.destroy(&call) && !state && !live);
    assert(contents(path) == "<END>\n");
    auto batched = std::find_if(m.functions.begin(), m.functions.end(), [](auto &fn) { return fn->name == "batched"; });
    assert(batched != m.functions.end());
    auto &b = (*batched)->desc;
    call.user = b.user;
    for (auto fail : {Failure::init, Failure::local, Failure::cancel, Failure::prepare, Failure::flush, Failure::none}) {
        failure = fail;
        batches.clear();
        call.other = &spec;
        if (fail == Failure::init || fail == Failure::local) {
            assert(!b.init(&call) && !state && !live && batches.empty());
            assert(std::strstr(error, fail == Failure::init ? "operator refused" : "local refused"));
        } else {
            assert(b.init(&call) && live == 3);
            call.other = nullptr;
            uint8_t valid[] = {1, 0};
            uint64_t ids[] = {1, 2};
            ib_string text[] = {{"a long text value", 17}, {}};
            ib_vector args[] = {{IB_BIGINT, ids, valid}, {IB_VARCHAR, text, valid}};
            call.count = call.argc = 2;
            call.args = args;
            assert(b.update(&call) && batches.empty());
            call.count = 1;
            text[0] = {"third long text", 15};
            if (fail == Failure::none) {
                assert(b.update(&call) && batches == std::vector<uint64_t>{3});
                text[0] = {"last", 4};
                assert(b.update(&call) && b.finalize(&call));
                assert((batches == std::vector<uint64_t>{3, 1}) && finishes == 3 && combines == 2);
            } else if (fail != Failure::cancel) {
                assert(!b.update(&call));
                assert(std::strstr(error, fail == Failure::prepare ? "null C++ COPY TO prepared batch" : "flush refused"));
                assert(!b.update(&call) && std::strstr(error, "already failed"));
                assert(!b.finalize(&call) && std::strstr(error, "already failed"));
            }
            assert(b.destroy(&call) && !live && !state);
            if (fail == Failure::cancel) assert(batches.empty());
            call.args = nullptr;
            call.argc = call.count = 0;
        }
        assert(!fs::exists(fs::path(opened).parent_path()));
        if (fail != Failure::none) assert(contents(path) == "<END>\n" && finishes == 2);
    }
    assert(contents(path) == "a long text value\n<NULL>\nthird long text\nlast\n<END>\n");
    assert(unlink(path) == 0);
    call.other = &spec;
    batches.clear();
    assert(b.init(&call) && b.finalize(&call) && b.destroy(&call));
    assert(batches.empty() && finishes == 4 && !live && !state && contents(path) == "<END>\n");
    auto dual = std::find_if(m.functions.begin(), m.functions.end(), [](auto &fn) { return fn->name == "dual"; });
    assert(dual != m.functions.end());
    const auto &d = (*dual)->desc;
    call.user = d.user;
    uint64_t id = 1;
    ib_vector args[] = {{IB_BIGINT, &id, &yes}, arg};
    for (auto mode : {0, 1}) {
        dual_mode = mode;
        batches.clear();
        call.other = &spec;
        assert(d.init(&call) && live == 2);
        call.other = nullptr;
        call.args = args;
        call.argc = 2;
        call.count = 1;
        assert(d.update(&call) && d.finalize(&call) && d.destroy(&call));
        assert(batches == std::vector<uint64_t>{1} && combines == 2 && !live && !state);
        assert(contents(path) == "input\n<END>\n");
        call.args = nullptr;
        call.argc = call.count = 0;
    }
    assert(unlink(path) == 0 && rmdir(root) == 0);
}
}

int main() {
    check("v2.0.0");
    check("v2.0.1");
    assert(arrow_data.expired());
}
