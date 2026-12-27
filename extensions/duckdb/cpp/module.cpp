#include "abi.hpp"

namespace ibcpp {
namespace {
struct Shape {
    std::vector<std::string> names;
    std::vector<ib_field> columns;
    size_t nodes = 1, depth = 1, bytes = 0;
};
}

uint64_t Module::shape(uint64_t kind, const std::vector<std::pair<std::string, uint64_t>> &children) {
    const bool spatial = kind == IB_GEOMETRY || kind == IB_GEOGRAPHY;
    const bool named = spatial || kind == IB_STRUCT || kind == IB_UNION;
    if (children.empty() || children.size() >= 4096 ||
        !(kind == IB_STRUCT || (kind == IB_LIST && children.size() == 1) ||
          (kind == IB_UNION && children.size() >= 2 && children.size() <= 256 &&
           children.front().first.empty() && children.front().second == IB_UTINYINT) ||
          (spatial && children.size() == 1 && children[0].second == IB_BLOB) ||
          (kind == IB_MAP && children.size() == 2)))
        throw std::runtime_error("invalid C++ extension type shape");
    size_t used = 0;
    for (size_t i = 0; i < shapes.size(); ++i) {
        used += static_cast<const Shape *>(fields[i].get())->bytes;
        const auto &t = shapes[i];
        if (t.kind != kind || t.count != children.size()) continue;
        size_t j = 0;
        while (j < t.count && t.fields[j].type == children[j].second &&
               (!named || t.fields[j].name == children[j].first)) ++j;
        if (j == t.count) return ib_nested_type_id(i);
    }
    if (shapes.size() >= 1024) throw std::runtime_error("too many C++ extension types");
    auto s = std::make_shared<Shape>();
    s->names.reserve(children.size());
    s->columns.reserve(children.size());
    s->bytes = children.size() * (sizeof(ib_field) + sizeof(std::string));
    for (auto &[name, type] : children) {
        if (!type) throw std::runtime_error("invalid C++ extension field type");
        if (type >= IB_NESTED(0)) {
            auto i = type - IB_NESTED(0);
            if (i >= shapes.size()) throw std::runtime_error("unknown C++ extension field type");
            auto &child = *static_cast<const Shape *>(fields[i].get());
            s->nodes += child.nodes;
            if (child.depth >= s->depth) s->depth = child.depth + 1;
        } else ++s->nodes;
        if (s->nodes > 4096 || s->depth > 32) throw std::runtime_error("C++ extension type too large");
        const char *label = nullptr;
        if (named) {
            const bool tag = kind == IB_UNION && s->columns.empty();
            if ((!spatial && !tag && name.empty()) || name.size() >= 4096 || name.find('\0') != std::string::npos)
                throw std::runtime_error(spatial ? "invalid C++ CRS" : "invalid C++ struct field name");
            s->bytes += name.size() + 1;
            s->names.push_back(name);
            label = s->names.back().c_str();
        }
        s->columns.push_back({label, type});
    }
    if (s->bytes + used > (64u << 20)) throw std::runtime_error("C++ extension type budget exhausted");
    fields.push_back(s);
    shapes.push_back({kind, children.size(), s->columns.data()});
    return ib_nested_type_id(shapes.size() - 1);
}

void Module::add(std::unique_ptr<Function> fn) {
    if (functions.size() >= 65535) throw std::runtime_error("too many C++ extension functions");
    auto &desc = fn->desc;
    // The worker still binds settings and formats by their original names.
    // Only the host sees the owner prefix, before any type alias metadata.
    if (publishing && ((desc.kind <= IB_TABLE && owner() != name) ||
                       desc.kind == IB_SETTING || desc.kind == IB_COPY)) {
        auto &raw = fn->descriptor_name.empty() ? fn->name : fn->descriptor_name;
        if (owner().size() + 1 + raw.size() > 4095) return skip(fn->name, "owner exceeds descriptor limit");
        fn->descriptor_name = owner() + ":" + raw;
        desc.flags |= IB_REGISTRATION_OWNER;
    }
    desc.name = fn->descriptor_name.empty() ? fn->name.c_str() : fn->descriptor_name.c_str();
    desc.args = fn->args.data();
    desc.argc = fn->args.size();
    desc.user = fn.get();
    if (desc.kind == IB_TABLE || ((desc.kind == IB_SCALAR || desc.kind == IB_AGGREGATE) &&
                                  (desc.flags & IB_PARAMETERS))) {
        if (!fn->names.empty()) fn->table.base.names = fn->names.data();
        fn->table.base.user = fn.get();
        desc.user = &fn->table.base;
        if (desc.flags & IB_WIDE_ARGS) {
            fn->wide = std::make_shared<ib_wide_parameters>(ib_wide_parameters{
                fn->table, fn->tail.empty() ? nullptr : fn->tail.data(), fn->keyword_type});
            desc.user = fn->wide.get();
        }
    }
    functions.push_back(std::move(fn));
}
}
