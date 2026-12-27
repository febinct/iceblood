// Exercise the registered cursor protocol. The provider is an in-memory
// destination whose only publication point is its finalize callback.
#include "copy.hpp"
#include "vectors.hpp"
#include <cassert>
#include <optional>

using namespace ibcpp;
namespace {
struct Declaration {
    virtual ~Declaration() = default;
    virtual void serialize(void *) { assert(false); }
    virtual std::unique_ptr<Declaration> clone() const { return std::make_unique<Declaration>(*this); }
    uint8_t parse = 3, kind = 29;
    char reserved[438]{};
    copy::Format format{};
};
struct State {
    virtual ~State() = default;
    std::vector<int64_t> rows;
};
copy::Owned create() { return copy::Owned(reinterpret_cast<copy::State *>(new State)); }

std::string path, format;
unsigned binds, starts, finishes;
std::vector<int64_t> published;
enum class Failure { none, bind, start, sink, finish, cancel };
Failure failure;
bool wrong_owner;

void options(void *, copy::OptionsInput &input) {
    for (auto name : {"__gdrive_in_place", "__gdrive_append", "__gdrive_overwrite", "__gdrive_create",
                      "__sharepoint_in_place", "__sharepoint_overwrite"})
        input.options.emplace(name, copy::Option{make_type(Module{}, IB_BOOL), 0});
    for (auto name : {"table_id", "range"})
        input.options.emplace(name, copy::Option{make_type(Module{}, IB_VARCHAR), 0});
}

copy::Owned bind(void *, copy::WriteInput &input, const copy::Columns &names, const copy::Types &types) {
    ++binds;
    assert(input.info.format == format && input.info.path == path);
    assert(names == copy::Columns{"id"} && types.size() == 1 && types[0].id() == 14);
    auto &args = input.info.options;
    if (format == "__gdrive_sheet_range") {
        assert(args.size() == 4 && args.at("__gdrive_in_place").front().data.lo);
        assert(args.at("__gdrive_append").front().data.lo && !args.at("__gdrive_create").front().data.lo);
        assert(args.at("range").front().bytes() == "T!A1");
    } else if (format == "__sharepoint_excel_range") {
        assert(args.size() == 3 && args.at("__sharepoint_in_place").front().data.lo);
        assert(args.at("__sharepoint_overwrite").front().data.lo && args.at("range").front().bytes() == "T!A1");
    } else assert(args.size() == 1 && args.at("table_id").front().bytes() == "tbl1");
    if (failure == Failure::bind) throw std::runtime_error("provider bind failed");
    return create();
}
copy::Owned global(void *, copy::State *, const std::string &target) {
    ++starts;
    assert(target == path);
    if (failure == Failure::start) throw std::runtime_error("provider initialization failed");
    return create();
}
void sink(void *, copy::State *, copy::State *, copy::State *local, void *chunk) {
    if (failure == Failure::sink) throw std::runtime_error("provider rejected row");
    auto n = at<std::optional<uint64_t>>(chunk, 24).value();
    for (uint64_t i = 0; i < n; ++i) {
        auto v = chunk_value(chunk, 0, i);
        at<State>(local).rows.push_back(v.is_null ? -1 : int64_t(v.data.lo));
    }
}
void combine(void *, copy::State *, copy::State *global, copy::State *local) {
    auto &src = at<State>(local).rows;
    auto &dst = at<State>(global).rows;
    dst.insert(dst.end(), src.begin(), src.end());
}
void finish(void *, copy::State *, copy::State *global) {
    ++finishes;
    if (failure == Failure::finish) throw std::runtime_error("provider finalization failed");
    published = at<State>(global).rows;
}
void entry(void *loader) {
    auto &m = connection_module(at<void *>(loader));
    Declaration planner, writer;
    planner.format.plan = &planner; // A private plan callback must never run.
    writer.format.bind = bind;
    writer.format.options = options;
    writer.format.global = global;
    writer.format.local = [](void *, copy::State *) { return create(); };
    writer.format.sink = sink;
    writer.format.combine = combine;
    writer.format.finalize = finish;
    auto pair = [&](const std::string &owner, const std::string &name, const std::string &destination) {
        RegistrationOwner scope(m, owner);
        assert(capture_copy(m, 29, name, &planner));
        std::string other = wrong_owner ? "other" : owner;
        RegistrationOwner override_owner(m, other);
        assert(capture_copy(m, 29, destination, &writer));
    };
    pair("gdrive", "sheet_range", "__gdrive_sheet_range");
    pair("sharepoint", "excel_range", "__sharepoint_excel_range");
    writer.format.plan = &writer;
    std::string provider = "feishu_bitable";
    RegistrationOwner scope(m, provider);
    assert(capture_copy(m, 29, provider, &writer));
}
const ib_function *find(Module &m, const std::string &name) {
    for (auto &f : m.functions) if (f->desc.kind == IB_COPY && f->name == name) return &f->desc;
    return nullptr;
}
void check(Module &m, const std::string &name, const std::vector<std::string> &keys, const char *rejected = nullptr) {
    auto &fn = *find(m, name);
    ib_field field{"id", IB_BIGINT};
    uint8_t valid[] = {1, 0};
    uint64_t yes = 1, no = 0;
    ib_string range{"T!A1", 4}, table{"tbl1", 4};
    std::vector<ib_field> fields;
    std::vector<ib_vector> values;
    for (auto &key : keys) {
        bool text = key == "range" || key == "table_id";
        fields.push_back({key.c_str(), uint64_t(text ? IB_VARCHAR : IB_BOOL)});
        if (text) values.push_back({IB_VARCHAR, key == "range" ? &range : &table, valid});
        else values.push_back({IB_BOOL, key == "create" ? &no : &yes, valid});
    }
    ib_copy spec{path.c_str(), 0, {1, &field, 0, nullptr}, keys.size(), fields.data(), values.data()};
    void *state = nullptr;
    char error[IB_ERROR_SIZE]{};
    ib_call call{};
    call.state = &state;
    call.other = &spec;
    call.user = fn.user;
    call.error = error;
    published.clear();
    binds = starts = finishes = 0;
    auto ok = fn.init(&call);
    if (rejected || failure == Failure::bind || failure == Failure::start) {
        assert(!ok && !state && !finishes && std::strstr(error, rejected ? rejected : "provider"));
        assert(binds == unsigned(!rejected) && starts == unsigned(!rejected && failure == Failure::start));
        return;
    }
    assert(ok && state && binds == 1 && starts == 1);
    uint64_t data[] = {42, 0};
    ib_vector column{IB_BIGINT, data, valid};
    call.other = nullptr;
    call.args = &column;
    call.count = 2;
    call.argc = 1;
    if (failure == Failure::sink) {
        assert(!fn.update(&call) && std::strstr(error, "provider rejected row"));
        assert(!fn.finalize(&call) && !finishes);
    } else {
        assert(fn.update(&call) && !finishes && published.empty());
        data[0] = 99;
        call.count = 1;
        assert(fn.update(&call) && !finishes && published.empty());
        if (failure == Failure::finish) {
            assert(!fn.finalize(&call) && std::strstr(error, "provider finalization failed"));
            assert(!fn.finalize(&call) && finishes == 1);
        } else if (failure == Failure::none) {
            assert(fn.finalize(&call) && finishes == 1);
            assert((published == std::vector<int64_t>{42, -1, 99}));
        }
    }
    assert(fn.destroy(&call) && !state);
    if (failure != Failure::none) assert(published.empty());
    if (failure == Failure::cancel) assert(!finishes);
}
void run(const std::string &version) {
    Module m;
    m.name = "provider_test";
    m.version = version;
    wrong_owner = false;
    load_catalog(m, entry);
    format = "__gdrive_sheet_range";
    path = "gdrive://Folder/Sheet";
    for (auto mode : {Failure::bind, Failure::start, Failure::sink, Failure::finish, Failure::cancel, Failure::none}) {
        failure = mode;
        check(m, "sheet_range", {"range", "append", "create"});
    }
    check(m, "sheet_range", {"overwrite", "append"}, "exclude each other");
    check(m, "sheet_range", {"__gdrive_in_place"}, "reserved");
    check(m, "sheet_range", {"use_tmp_file"}, "USE_TMP_FILE");
    check(m, "sheet_range", {"bogus"}, "unknown");
    check(m, "__gdrive_sheet_range", {}, "use FORMAT sheet_range");
    path = "Finance/plan.xlsx";
    format = "__sharepoint_excel_range";
    check(m, "excel_range", {"range", "overwrite"});
    check(m, "excel_range", {"append"}, "APPEND");
    path = "https://team.feishu.cn/base/ABC";
    format = "feishu_bitable";
    check(m, "feishu_bitable", {"table_id"});
    check(m, "feishu_bitable", {"overwrite"}, "OVERWRITE");
    Module mismatched;
    mismatched.name = "provider_test";
    mismatched.version = version;
    wrong_owner = true;
    load_catalog(mismatched, entry);
    assert(!find(mismatched, "sheet_range") && !find(mismatched, "excel_range"));
}
}
int main() {
    run("v2.0.0");
    run("v2.0.1");
}
