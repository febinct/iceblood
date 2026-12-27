#pragma once
#include "types.hpp"
#include <unordered_map>

namespace ibcpp {
// The host sees the storage type, but the extension must receive its exact
// declaration, including aliases on children. JSON has its own host tag.
uint64_t alias_type(Module &, const LogicalType &, uint64_t storage);
bool has_alias(const LogicalType &);
std::string sql_alias(const LogicalType &);
std::string encoded_alias(const LogicalType &);
void describe_aliases(Function &);
ib_field aliased_field(std::string &name, uint64_t tag, const LogicalType &type);

struct TypeConstructors {
    std::string name;
    std::vector<std::shared_ptr<const void>> definitions;
};
static_assert(sizeof(TypeConstructors) == 56);

TypeConstructors type_constructors(const std::string &name, const void *info);
std::string type_key(std::string name);

// A registered type occupies a separate namespace from functions. Keep
// replaced entries alive as long as the package can hold a catalog pointer.
template<class Entry> class TypeRegistry {
    struct TypeEntry {
        Entry entry;
        void *catalog, *schema;
        std::byte dependencies[56]{};
        LogicalType type;
        TypeConstructors constructors;
    };
    static_assert(offsetof(TypeEntry, type) == 328 && offsetof(TypeEntry, constructors) == 336);

    std::unordered_map<std::string, TypeEntry *> current;
    std::vector<std::unique_ptr<TypeEntry>> owned;

public:
    size_t count() const { return owned.size(); }

    Entry *find(const std::string &name) const {
        auto it = current.find(type_key(name));
        return it == current.end() ? nullptr : &it->second->entry;
    }
    const LogicalType *lookup_type(const std::string &name) const {
        auto it = current.find(type_key(name));
        return it == current.end() ? nullptr : &it->second->type;
    }

    template<class Visitor> void scan(const Visitor &visit) const {
        auto n = owned.size();
        for (size_t i = 0; i < n; ++i) {
            auto &entry = owned[i]->entry;
            if (find(entry.name) == &entry) visit(entry);
        }
    }

    Entry *create(Module &m, const void *info, void *catalog, void *schema, void (**methods)(), uint64_t oid) {
        auto &path = at<std::vector<std::string>>(info, 264);
        if (path.empty() || path.back().empty() || path.back().size() > 4095 ||
            path.back().find('\0') != std::string::npos)
            throw std::runtime_error("invalid C++ type name");
        auto &name = path.back();
        auto conflict = at<uint8_t>(info, 10);
        if (conflict > 2) throw std::runtime_error("unsupported C++ type conflict mode");
        if (find(name)) {
            if (conflict == 1) return nullptr;
            if (!conflict) throw std::runtime_error("C++ type already exists: " + name);
        }
        if (count() >= 65535) throw std::runtime_error("too many C++ type registrations");
        auto &type = at<LogicalType>(info, 320);
        if (!type.info || !type.id() || at<void *>(info, 328)) {
            m.skip(name, "unsupported C++ type declaration");
            return nullptr;
        }
        auto item = std::unique_ptr<TypeEntry>(new TypeEntry{
            Entry(oid, 8, name), catalog, schema, {}, type, type_constructors(name, info)});
        auto &entry = item->entry;
        entry.vptr = methods;
        entry.extension = m.name;
        entry.temporary = at<bool>(info, 11);
        entry.internal = at<bool>(info, 12);
        owned.push_back(std::move(item));
        current[type_key(name)] = owned.back().get();
        return &entry;
    }
};
}
