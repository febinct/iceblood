// A package with a regular COPY writer and a bind-time choice of scan.
// Keep the fixture's ABI offsets independent of the adapter's declarations.
#include "catalog.hpp"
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
int live, combines, finishes;
bool reject, reject_finish;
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
    assert(at<std::string>(info, 48) == "records" && !at<bool>(info, 80));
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
    state->file.open(path, std::ios::out);
    assert(state->file);
    return state;
}
Owned local(void *, State &) { return std::make_unique<State>(); }
void write_rows(void *, State &, State &, State &local, void *chunk) {
    if (reject) throw std::runtime_error("rejected batch");
    auto n = at<std::optional<uint64_t>>(chunk, 24).value();
    for (size_t i = 0; i < n; ++i) {
        auto value = chunk_value(chunk, 0, i);
        local.pending.push_back(value.is_null ? "<NULL>" : value.bytes());
    }
}
void combine(void *, State &, State &global, State &local) {
    ++combines;
    for (auto &s : local.pending) global.file << s << '\n';
}
void finish(void *, State &, State &global) {
    ++finishes;
    global.file << "<END>\n";
    global.file.close();
    if (reject_finish) throw std::runtime_error("rejected finalize");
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
    bool patch = connection_module(db).version == "v2.0.1";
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
    set(19, read_rows);
    create(schema, {}, r);
    // A write-only declaration must not open a file without both
    // callbacks to flush local and global state.
    for (auto slot : {8, 9}) {
        auto incomplete = r;
        incomplete.path.back() = slot == 8 ? "no_combine" : "no_finalize";
        incomplete.callbacks[slot] = nullptr;
        incomplete.callbacks[19] = nullptr;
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
    auto found = std::find_if(m.functions.begin(), m.functions.end(), [](auto &f) { return f->desc.kind == IB_COPY; });
    assert(found != m.functions.end());
    assert(std::count_if(m.functions.begin(), m.functions.end(),
                         [](auto &fn) { return fn->desc.kind == IB_COPY; }) == 1);
    const auto &f = (*found)->desc;
    assert(f.state_size == sizeof(void *) && !f.flags && !f.result && !f.argc);
    char root[] = "/tmp/cpp-copy-XXXXXX";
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
    combines = finishes = 0;
    for (bool fail : {true, false}) {
        reject = fail;
        assert(f.init(&call) && live == 3);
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
            assert(!combines && !finishes);
        } else {
            assert(f.update(&call));
            call.count = 1;
            text[0] = {"last", 4};
            assert(f.update(&call));
            assert(f.finalize(&call) && combines == 1 && finishes == 1);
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
    assert(f.init(&call) && live == 3);
    call.other = nullptr;
    assert(f.finalize(&call) && combines == 2 && finishes == 2);
    assert(f.destroy(&call) && !state && !live);
    assert(contents(path) == "<END>\n");
    assert(unlink(path) == 0 && rmdir(root) == 0);
}
}

int main() {
    check("v2.0.0");
    check("v2.0.1");
    assert(arrow_data.expired());
}
