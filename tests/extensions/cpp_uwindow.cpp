#include "context.hpp"
#include "registration.hpp"
#include "types.hpp"
#include <cassert>

using namespace ibcpp;

namespace {
struct Parameter {
    std::string name;
    LogicalType type;
    std::shared_ptr<Value> value;
    uint8_t kind = layout::standard;
};
int bindings, released;
struct Data {
    virtual ~Data() { ++released; }
};
struct Definition {
    char prefix[40]{};
    std::string extra;
    char path[56]{};
    std::vector<Parameter> params;
    std::shared_ptr<void> options;
    LogicalType result;
    uint8_t properties[16]{};
    std::unique_ptr<void, Destroy> (*bind)(void *) = [](void *input) {
        auto &args = *at<std::vector<void *> *>(input, 16);
        assert(args.size() == 2 && !constant_value(args[0]));
        auto k = constant_value(args[1]);
        assert(k && k->data.lo == 2);
        ++bindings;
        return std::unique_ptr<void, Destroy>(new Data);
    };
    void *bounds = nullptr, *sharing = this, *global = this, *local = this, *sink = nullptr;
    void *finalize = this, *evaluate = this, *remaining[5]{};
    std::shared_ptr<void> info;
    uint8_t op = 111;
};
static_assert(sizeof(Parameter) == layout::parameter_size && offsetof(Definition, op) == 312);

void check() {
    Module m;
    m.name = "spatial";
    m.version = "v2.0.1";
    auto definition = std::make_shared<Definition>();
    auto geometry = m.shape(IB_GEOMETRY, {{"", IB_BLOB}});
    definition->params = {{"geom", make_type(m, geometry), {}}, {"k", make_type(m, IB_INTEGER), {}}};
    definition->result = make_type(m, IB_BIGINT);
    publish(m, layout::window, "unknown", {definition});
    assert(m.functions.empty());
    publish(m, layout::window, "st_clusterkmeans", {definition});
    assert(m.functions.size() == 1);
    auto &fn = *m.functions[0];
    assert(fn.desc.flags & IB_WINDOW);
    ib_call_with_types frame{};
    frame.present = 3;
    auto &call = frame.base;
    call.user = &fn;
    call.argc = 2;
    uint64_t mask = 0;
    call.other = &mask;
    char error[IB_ERROR_SIZE]{};
    call.error = error;
    uint8_t valid[]{1, 1, 0, 1};
    int64_t k[] = {2, 2, 2, 2};
    char point[3][21]{{1, 1}, {1, 1}, {1, 1}};
    double x = 11;
    std::memcpy(point[1] + 5, &x, sizeof(x));
    ib_string values[] = {{point[0], 21}, {point[1], 21}, {}, {point[2], 21}};
    ib_vector args[] = {{geometry, values, valid}, {IB_INTEGER, k, valid}};
    call.args = args;
    ib_table_schema schema{};
    call.out = reinterpret_cast<ib_vector *>(&schema);
    call.count = 1;
    assert(!fn.desc.init(&call) && std::strstr(error, "constant") && !bindings);
    mask = 2;
    assert(fn.desc.init(&call) && schema.count == 1 && schema.columns[0].type == IB_BIGINT);
    call.release(call.owner);
    call.release = nullptr;
    assert(bindings == 1 && released == 1);

    int64_t labels[4]{};
    uint8_t returned[4]{};
    ib_vector output{IB_BIGINT, labels, returned};
    call.out = &output;
    call.count = 4;
    assert(fn.desc.scalar(&call));
    assert(returned[0] && returned[1] && !returned[2] && returned[3]);
    assert(labels[0] == 0 && labels[1] == 1 && labels[3] == 0);
    assert(bindings == 1);
    values[1].size = 5;
    assert(!fn.desc.scalar(&call) && std::strstr(error, "truncated"));
}
}

int main() { check(); }
