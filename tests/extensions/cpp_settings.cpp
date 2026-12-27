// Exercise the native setting descriptors as the worker does. A package
// callback may observe the previous setting, reject SET, or rewrite it.
#include "catalog.hpp"
#include "config_services.hpp"
#include "context.hpp"
#include "settings.hpp"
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

void check(bool legacy) {
    Module m;
    m.name = "options";
    m.version = legacy ? "v2.0.0" : "v2.0.1";
    load_catalog(m, install);
    publish_settings(m);
    assert(m.functions.size() == 7);
    for (const auto &fn : m.functions) {
        auto &desc = fn->desc;
        assert(desc.kind == IB_SETTING && desc.result == IB_VARCHAR && desc.argc == 2);
        assert(desc.args[0] == IB_BIGINT && desc.args[1] == IB_VARCHAR);
        assert(desc.user == fn.get() && desc.scalar && !desc.state_size);
    }
    auto &flag = m.functions[0]->desc;
    assert(!std::strcmp(flag.name, "flag") && flag.flags == ((IB_BOOL << 16) | IB_SETTING_GLOBAL));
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
            assert(lookup_setting(m, limit.name, v, client) == 1 && v.data.lo == 8);
        assert(lookup_setting(m, limit.name, v, other.client()) == 0 && v.data.lo == 21);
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
    check(true);
    check(false);
}
