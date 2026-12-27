// Exercise the native setting descriptors as the worker does. A package
// callback may observe the previous setting, reject SET, or rewrite it.
#include "catalog.hpp"
#include "config_services.hpp"
#include "context.hpp"
#include "settings.hpp"
#include "vectors.hpp"
#include <cassert>

using namespace ibcpp;
namespace {
void adjust(void *client, uint8_t scope, Value &value) {
    auto &m = connection_module(at<std::shared_ptr<void>>(client, 16).get());
    Value previous;
    auto found = lookup_setting(m, "LIMIT_ROWS", previous, client);
    if (value.data.lo == 13) {
        assert(found == 1 && previous.data.lo == 8);
        throw std::runtime_error("rejected value");
    }
    if (value.data.lo == 7) assert(!scope && found == 0 && previous.data.lo == 5);
    if (!value.is_null) ++value.data.lo;
}

void expand(void *, uint8_t, Value &value) {
    if (value.is_null) return;
    if (value.bytes() == "large") value.set_bytes(std::string((8u << 20) + 1, 'x'));
    else if (value.bytes() == "bad") value.set_bytes("\xff");
}

void install(void *loader) {
    auto &m = connection_module(at<void *>(loader));
    Option option;
    option.description = "Maximum number of rows";
    option.type = make_type(m, IB_UTINYINT);
    option.value = {option.type, false, {5, 0}};
    option.scope = 2;
    option.set = reinterpret_cast<void (*)()>(adjust);
    add_setting(m, "limit_rows", option);

    Option flag;
    flag.type = make_type(m, IB_BOOL);
    flag.value = {make_type(m, IB_INTEGER), false, {1, 0}};
    flag.scope = 3;
    flag.session = false;
    flag.debug = true;
    add_setting(m, "flag", flag);

    Option label;
    label.type = make_type(m, IB_VARCHAR);
    label.set = reinterpret_cast<void (*)()>(expand);
    add_setting(m, "label", label);
    label.value.type = label.type;
    label.deprecated = true;
    add_setting(m, "nullable", label);

    Option names;
    names.type = make_type(m, m.shape(IB_LIST, {{"", IB_VARCHAR}}));
    names.value.type = names.type;
    Value name{label.type};
    name.set_bytes("NULL");
    Value other{label.type};
    other.set_bytes("a,\"\\");
    names.value.set_children({name, Value{label.type}, other});
    add_setting(m, "names", names);

    Option periods;
    periods.type = make_type(m, m.shape(IB_LIST, {{"", IB_INTEGER}}));
    periods.value.type = periods.type;
    periods.value.set_children({Value{periods.type.child(), false, {7, 0}}, Value{periods.type.child()}});
    add_setting(m, "periods", periods);
    Option since;
    since.type = make_type(m, IB_DATE);
    since.value = Value{since.type, false, {1, 0}};
    add_setting(m, "since", since);
}

std::string run(const ib_function &fn, uint64_t op = 0, const char *value = nullptr,
                const char *error = nullptr, bool hidden = false) {
    ib_string input{value, value ? std::strlen(value) : 0}, output{};
    uint8_t valid = 1, supplied = value != nullptr, returned = 0;
    ib_vector args[] = {{IB_BIGINT, &op, &valid}, {IB_VARCHAR, &input, &supplied}};
    ib_vector out{IB_VARCHAR, &output, &returned};
    char buffer[IB_ERROR_SIZE]{};
    ib_call call{1, 2, args, &out, nullptr, nullptr, fn.user, buffer, nullptr, nullptr};
    auto ok = fn.scalar(&call);
    if (error) {
        assert(!ok && std::strstr(buffer, error) && !returned);
        return {};
    }
    if (hidden) {
        assert(ok && !returned && !call.release);
        return {};
    }
    assert(ok && returned && output.data && call.release);
    std::string result(output.data, output.size);
    call.release(call.owner);
    return result;
}

std::string expected(uint64_t tag, bool local, const char *text) {
    std::string result{char(tag), char(text != nullptr), char(local)};
    if (text) result += text;
    return result;
}

void check_enum(bool legacy) {
    // Foreign ENUM metadata includes a VARCHAR vector in dictionary order.
    struct Dictionary {
        void *vptr = nullptr;
        uint8_t kind = 6, id = enum_id, physical = 2, immortal = 1;
        uint32_t refs = 0;
        std::string alias;
        void *extension = nullptr;
        LogicalType strings;
        std::shared_ptr<void> buffer;
        uint8_t dictionary = 1;
        uint64_t count = 2;
    } dict;
    static_assert(offsetof(Dictionary, strings) == 56 && offsetof(Dictionary, count) == 88);
    Module m;
    m.name = "enum_settings";
    m.version = legacy ? "v2.0.0" : "v2.0.1";
    load_catalog(m, [](void *) {});
    ib_string labels[] = {{"magrittr", 8}, {"native", 6}};
    uint8_t valid[] = {1, 1};
    ib_vector input{IB_VARCHAR, labels, valid};
    Chunk values(m, &input, 1, 2);
    dict.strings = copy_type(values.vector());
    dict.buffer = at<std::shared_ptr<void>>(values.vector(), 8);
    Option option;
    option.type = LogicalType(reinterpret_cast<TypeInfo *>(&dict));
    option.scope = 3;
    option.set = reinterpret_cast<void (*)()>(+[](void *, uint8_t, Value &v) {
        if (v.is_null) return;
        assert(v.type.id() == enum_id && v.data.lo < 2);
        if (v.data.lo == 1) {
            // A setter can replace the enum with its public spelling.
            v.type = make_type(Module{}, IB_VARCHAR);
            v.set_bytes("native");
        }
    });
    add_setting(m, "syntax", option);
    publish_settings(m);
    assert(m.functions.size() == 1);
    auto &fn = m.functions.front()->desc;
    assert((fn.flags >> 16) == IB_VARCHAR);
    assert(run(fn) == expected(0, false, nullptr));
    assert(run(fn, 6, "magrittr") == expected(IB_VARCHAR, false, "magrittr"));
    run(fn, 6, "Native", "unknown C++ enum label");
    assert(run(fn) == expected(IB_VARCHAR, false, "magrittr"));
    assert(run(fn, 6, "native") == expected(IB_VARCHAR, false, "native"));
    Value actual;
    assert(lookup_setting(m, "syntax", actual) == 0 && actual.type.id() == 25 && actual.bytes() == "native");
    assert(run(fn, 10) == expected(0, false, nullptr));
}

void check(bool legacy) {
    Module m;
    m.name = "options";
    m.version = legacy ? "v2.0.0" : "v2.0.1";
    m.loading_dependency = true;
    load_catalog(m, install);
    m.name = "consumer";
    m.loading_dependency = false;
    load_catalog(m, [](void *) {});
    publish_settings(m);
    assert(m.functions.size() == 7);
    for (const auto &fn : m.functions) {
        auto &desc = fn->desc;
        assert(desc.kind == IB_SETTING && desc.result == IB_VARCHAR && desc.argc == 2);
        assert(desc.args[0] == IB_BIGINT && desc.args[1] == IB_VARCHAR);
        assert(desc.user == fn.get() && desc.scalar && !desc.state_size);
    }
    auto &flag = m.functions[0]->desc;
    assert(!std::strcmp(flag.name, "options:flag") &&
           flag.flags == ((IB_BOOL << 16) | IB_SETTING_GLOBAL | IB_REGISTRATION_OWNER));
    run(flag, 12, nullptr, nullptr, true);
    assert(run(flag) == expected(IB_INTEGER, false, "1"));
    assert(run(flag, 4, "FaLse") == expected(IB_BOOL, false, "false"));
    run(flag, 4, "not-bool", "invalid value");
    run(flag, 5, "true", "extension setting");
    assert(run(flag) == expected(IB_BOOL, false, "false"));
    assert(run(flag, 8) == expected(IB_INTEGER, false, "1"));

    auto &label = m.functions[1]->desc;
    assert(run(label, 12).empty());
    assert(run(label) == expected(0, false, nullptr));
    auto &nullable = m.functions[4]->desc;
    run(nullable, 12, nullptr, nullptr, true);
    assert(run(nullable) == expected(0, false, nullptr));
    assert(run(nullable, 6) == expected(IB_VARCHAR, false, nullptr));
    assert(run(nullable, 10) == expected(0, false, nullptr));
    assert(run(label, 5, "") == expected(IB_VARCHAR, true, ""));
    assert(run(label, 5, "NULL") == expected(IB_VARCHAR, true, "NULL"));
    run(label, 6, "large", "8 MiB");
    run(label, 5, "bad", "UTF-8");
    assert(run(label) == expected(IB_VARCHAR, true, "NULL"));
    Value stored;
    assert(lookup_setting(m, "label", stored) == 3);
    assert(run(label, 5) == expected(IB_VARCHAR, true, nullptr));

    auto &limit = m.functions[2]->desc;
    assert(run(limit, 12) == "Maximum number of rows");
    run(limit, 12, "1", "operation");
    assert(run(limit) == expected(IB_UTINYINT, false, "5"));
    assert(run(limit, 4, "7") == expected(IB_UTINYINT, true, "8"));
    run(limit, 4, "13", "rejected value");
    run(limit, 5, "256", "invalid value");
    run(limit, 4, "-1", "invalid value");
    run(limit, 7, "1", "operation");
    run(limit, 9, "1", "operation");
    assert(run(limit, 6, "20") == expected(IB_UTINYINT, true, "8"));
    {
        Context bind(m, Context::Role::bind), query(m), other(m, Context::Role::connection);
        Value v;
        for (auto *client : {query.client(), bind.client()})
            assert(lookup_setting(m, "limit_rows", v, client) == 1 && v.data.lo == 8);
        assert(lookup_setting(m, "limit_rows", v, other.client()) == 0 && v.data.lo == 21);
    }
    assert(run(limit, 9) == expected(IB_UTINYINT, legacy, legacy ? "6" : "21"));
    assert(run(limit, 10) == expected(IB_UTINYINT, legacy, legacy ? "6" : "5"));
    auto &names = m.functions[3]->desc;
    assert(run(m.functions[5]->desc) == expected(IB_LIST, false, "[7, NULL]"));
    assert(run(m.functions[6]->desc) == expected(IB_DATE, false, "1970-01-02"));
    assert((names.flags >> 16) == IB_NESTED(0));
    assert(run(names) == expected(IB_LIST, false, R"(['NULL', NULL, 'a,"\\'])"));
}
}

int main() {
    check_enum(true);
    check_enum(false);
    check(true);
    check(false);
}
