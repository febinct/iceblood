#include "hooks.hpp"

namespace ibcpp {
namespace {
std::string input(const ib_vector &column) {
    if (column.type != IB_VARCHAR || !column.valid || !*column.valid || !column.data)
        throw std::runtime_error("expected non-null extension hook argument");
    auto &value = *static_cast<const ib_string *>(column.data);
    if (!value.size) return {};
    if (!value.data || value.size > (64u << 20)) throw std::runtime_error("invalid extension hook input");
    return std::string(value.data, value.size);
}

int32_t invoke(ib_call *call) {
    return guarded(call, [&] {
        if (call->argc != 3 || call->count != 1 || !call->args || !call->user ||
            !call->out || !call->out->valid || !call->out->data || call->out->type != IB_VARCHAR)
            throw std::runtime_error("invalid extension hook call");
        const auto &fn = *static_cast<Function *>(call->user);
        auto &hook = *static_cast<Hook *>(fn.data.get());
        auto value = hook(input(call->args[0]), input(call->args[1]), input(call->args[2]));
        *call->out->valid = value.has_value();
        if (!value) return;
        if (value->size() > (64u << 20)) throw std::runtime_error("extension hook result too large");
        auto result = std::make_unique<std::string>(std::move(*value));
        *static_cast<ib_string *>(call->out->data) = {result->data(), result->size()};
        call->owner = result.release();
        call->release = [](void *p) { delete static_cast<std::string *>(p); };
    });
}
}

void add_hook(Module &module, const std::string &domain, Hook hook) {
    if (!hook || domain.empty()) throw std::runtime_error("invalid extension hook");
    for (auto &fn : module.functions)
        if (fn->desc.kind == IB_HOOK && fn->name == domain)
            throw std::runtime_error("duplicate extension hook: " + domain);
    auto fn = std::make_unique<Function>();
    fn->module = &module;
    fn->name = domain;
    fn->args = {IB_VARCHAR, IB_VARCHAR, IB_VARCHAR};
    fn->desc.kind = IB_HOOK;
    if (domain == "macro") fn->desc.flags = IB_QUALIFY_ON_CONFLICT;
    fn->desc.result = IB_VARCHAR;
    fn->desc.scalar = invoke;
    fn->data = std::make_shared<Hook>(std::move(hook));
    module.add(std::move(fn));
}
}
