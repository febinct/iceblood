#include "aliases.hpp"
#include "catalog.hpp"
#include "vectors.hpp"
#include <cassert>
#include <functional>
using namespace ibcpp;

namespace {
template<class F> void rejects(F operation) {
    try {
        operation();
    } catch (const std::runtime_error &) {
        return;
    }
    assert(false);
}

struct CatalogEntry;
struct Transaction { uint64_t words[5]; };
struct Lookup { uint8_t kind; std::vector<std::string> path; };
struct Create {
    char padding[9]{};
    uint8_t kind = 8, conflict = 0;
    bool temporary = true, internal = true;
    char other[251]{};
    std::vector<std::string> path{"main", "S2_CELL"};
    std::string empty;
    LogicalType type;
    void *query = nullptr;
    TypeConstructors constructors;
};
static_assert(offsetof(Create, type) == 320 && offsetof(Create, constructors) == 336);

struct Modifier {
    std::string name;
    LogicalType type;
    std::shared_ptr<Value> value;
    uint8_t kind, named;
};
struct Supplied {
    virtual ~Supplied() = default;
    std::string name, extra = "with precision";
    std::vector<std::string> path;
    std::string empty;
    std::vector<Modifier> modifiers;
    std::shared_ptr<void> kwargs;
    LogicalType result = type_type();
    LogicalType (*bind)(const void *) = [](const void *) { return type_type(); };
};
static_assert(sizeof(Modifier) == 64 && sizeof(Supplied) == 184);

template<class T> T method(void *p, size_t slot) { return at<T>(at<void *>(p), slot * sizeof(void *)); }

template<bool patch> void install(void *loader) {
    auto *db = at<void *>(loader);
    auto *manager = at<void *>(db, patch ? 1712 : 1656);
    auto *catalog = at<void *>(at<void *>(manager, 8), 392);
    auto schema_for = method<void *(*)(void *, Transaction, const Lookup &, uint8_t)>(catalog, 9);
    auto *schema = schema_for(catalog, {}, {2, {"main"}}, 0);
    auto create = method<void *(*)(void *, Transaction, Create &)>(schema, patch ? 31 : 30);
    auto lookup = method<void *(*)(void *, Transaction, const Lookup &)>(schema, patch ? 32 : 31);
    auto scan = method<void (*)(void *, uint8_t, const std::function<void(CatalogEntry &)> &)>(schema, 19);

    Module storage;
    Create info;
    info.type = make_type(storage, IB_UBIGINT);
    info.type.set_alias("S2_CELL");
    auto *original = create(schema, {}, info);
    assert(original && at<uint8_t>(original, 16) == 8);
    assert(at<void *>(original, 256) == catalog && at<void *>(original, 264) == schema);
    assert(at<LogicalType>(original, 328) == info.type);
    auto &constructors = at<TypeConstructors>(original, 336);
    assert(constructors.name == "S2_CELL" && constructors.definitions.size() == 1);
    auto *identity = constructors.definitions.front().get();
    assert(at<LogicalType>(identity, 168).id() == 6);
    struct Input { void *context; const LogicalType *base; } input{nullptr, &info.type};
    auto bind = at<LogicalType (*)(const void *)>(identity, 176);
    assert(bind(&input) == info.type);

    info.path.back() = "s2_cell";
    assert(lookup(schema, {}, {8, info.path}) == original);
    assert(!lookup(schema, {}, {26, info.path}));
    rejects([&] { create(schema, {}, info); });
    info.conflict = 1;
    assert(!create(schema, {}, info));
    info.conflict = 2;
    info.type.set_alias("S2_CELL_CENTER");
    info.constructors = constructors;
    auto supplied = std::make_shared<Supplied>();
    supplied->modifiers.push_back({"precision", make_type(storage, IB_INTEGER), std::make_shared<Value>(), 1, 1});
    info.constructors.definitions.push_back(supplied);
    auto *next = create(schema, {}, info);
    assert(next && next != original && next == lookup(schema, {}, {8, {"S2_CELL"}}));
    assert(at<LogicalType>(original, 328).alias() == "S2_CELL");
    assert(at<LogicalType>(next, 328).alias() == "S2_CELL_CENTER");
    auto &replacement = at<TypeConstructors>(next, 336);
    assert(replacement.name == "s2_cell" && replacement.definitions.size() == 2);
    auto &first = replacement.definitions[0];
    auto &second = replacement.definitions[1];
    assert(first.get() != identity && second.get() != supplied.get());
    for (auto &definition : replacement.definitions) {
        assert(at<std::string>(definition.get(), 8) == "s2_cell");
        assert(at<std::vector<std::string>>(definition.get(), 72) ==
               std::vector<std::string>({"system", "main", "s2_cell"}));
    }
    assert(at<std::string>(identity, 8) == "S2_CELL");
    assert(at<std::vector<std::string>>(identity, 72).back() == "S2_CELL");
    assert(supplied->name.empty() && supplied->path.empty());
    assert(at<decltype(bind)>(first.get(), 176)(&input) == info.type);
    assert(at<decltype(bind)>(second.get(), 176) == supplied->bind);
    assert(at<std::string>(second.get(), 40) == "with precision");
    auto &modifiers = at<std::vector<Modifier>>(second.get(), 128);
    assert(modifiers.size() == 1 && modifiers[0].name == "precision");
    assert(modifiers[0].value == supplied->modifiers[0].value);
    supplied->modifiers.clear();
    assert(modifiers[0].type == make_type(storage, IB_INTEGER));
    size_t count = 0;
    scan(schema, 8, [&](CatalogEntry &entry) {
        assert(&entry == next);
        ++count;
    });
    assert(count == 1);
}
}

int main() {
    Module m;
    auto json = make_type(m, IB_JSON);
    assert(json.alias() == "JSON" && !has_alias(json) && read_type(m, &json) == IB_JSON);
    auto blob = make_type(m, IB_BLOB);
    auto geography = blob;
    geography.set_alias("GEOGRAPHY");
    assert(blob.alias().empty() && !(blob == geography) && has_alias(geography));
    assert(read_type(m, &geography) == IB_BLOB);
    blob.set_alias("JSON");
    rejects([&] { read_type(m, &blob); });
    blob.set_alias(std::string("bad\0name", 8));
    rejects([&] { read_type(m, &blob); });

    auto list = m.shape(IB_LIST, {{"", IB_UBIGINT}});
    auto cells = make_type(m, list);
    at<LogicalType>(cells.info, 56).set_alias("S2_CELL");
    assert(has_alias(cells));
    assert(sql_alias(cells) == "S2_CELL[]");
    std::string column = "cells:values";
    auto field = aliased_field(column, list, cells);
    assert(field.type == (IB_ALIASED_FIELD | list) && std::string(field.name) == "53325f43454c4c5b5d:cells:values");
    cells.set_alias("S2_CELL_UNION");
    assert(sql_alias(cells) == "S2_CELL_UNION");
    assert(read_type(m, &cells) == list && cells.child().alias() == "S2_CELL");

    uint8_t valid[] = {1, 0};
    uint8_t written[2]{};
    std::string raw("\1\0\0\0\1", 5);
    raw.append(16, '\0');
    raw[5] = 42;
    ib_string packed[] = {{raw.data(), raw.size()}, {}}, output[2]{};
    ib_vector arg{list, packed, valid}, result{list, output, written};
    std::vector<LogicalType> logical{cells};
    // A cast can construct its output with LIST(UBIGINT) or LIST(S2_CELL).
    // Both must acquire the declared aliases, including for child vectors.
    Chunk converted(m, std::vector<uint64_t>{list}, 2, &logical);
    auto storage = make_value(m, arg);
    set_vector_value(converted.vector(), 0, storage);
    auto converted_value = vector_value(converted.vector(), 0);
    assert(converted_value.type == cells && converted_value.children()[0].type == cells.child());
    assert(converted_value.children()[0].data.lo == 42);
    auto &child = at<LogicalType>(storage.type.info, 56);
    child.set_alias("S2_CELL");
    storage.set_children({Value{child, false, {73, 0}}});
    set_vector_value(converted.vector(), 1, storage);
    assert(vector_value(converted.vector(), 1).children()[0].data.lo == 73);
    child.set_alias("unrelated");
    rejects([&] { set_vector_value(converted.vector(), 0, storage); });
    child = make_type(m, IB_BIGINT);
    rejects([&] { set_vector_value(converted.vector(), 0, storage); });
    storage.type = make_type(m, list);
    storage.type.set_alias("different_list");
    rejects([&] { set_vector_value(converted.vector(), 0, storage); });

    Chunk chunk(m, &arg, 1, 2, 0, 0, &logical);
    auto value = chunk_value(chunk.chunk(), 0, 0);
    assert(value.type == cells && value.children()[0].type.alias() == "S2_CELL");
    assert(value.children()[0].data.lo == 42);
    auto absent = chunk_value(chunk.chunk(), 0, 1);
    assert(absent.is_null && absent.type == cells);
    ib_call call{};
    call.out = &result;
    call.count = 2;
    chunk.copy(call, 2);
    assert(written[0] && !written[1] && std::string(output[0].data, output[0].size) == raw);
    call.release(call.owner);
    call = {};
    call.out = &result;
    call.count = 2;
    at<LogicalType>(chunk.vector()) = make_type(m, list);
    rejects([&] { chunk.copy(call, 2); });

    for (bool patch : {false, true}) {
        Module module;
        module.name = "type_test";
        module.version = patch ? "v2.0.1" : "v2.0.0";
        load_catalog(module, patch ? install<true> : install<false>);
    }
}
