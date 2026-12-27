#pragma once
#include "types.hpp"

#include <algorithm>
#include <unordered_map>

namespace ibcpp::tables {
// The table ABI passes a unique_ptr to each state by value. Its first
// virtual entries are the complete and deleting destructors.
struct State;
using Owned = std::unique_ptr<State, Destroy>;
static_assert(sizeof(Owned) == sizeof(void *));
using Types = std::vector<LogicalType>;
using Names = std::vector<std::string>;
struct BindInput;
struct InitInput;
struct ScanInput;
using Bind = Owned (*)(void *, BindInput &, Types &, Names &);
using Replace = Owned (*)(void *, BindInput &);
using BindOperator = Owned (*)(void *, BindInput &, uint64_t, Names &);
using Global = Owned (*)(void *, InitInput &);
using Local = Owned (*)(void *, InitInput &, State *);
using Scan = void (*)(void *, ScanInput &, void *);
using InOut = uint8_t (*)(void *, ScanInput &, void *, void *);

// The polymorphic SimpleFunction base precedes the callbacks in the
// declaration. The non-polymorphic bound object starts at the callbacks.
constexpr size_t behavior_offset = 176;
struct Behavior {
    Bind bind;
    Replace replace;
    BindOperator bind_operator;
    Global global;
    Local local;
    Scan scan;
    InOut in_out;
    uint8_t (*in_out_final)(void *, ScanInput &, void *);
    unsigned char optional_callbacks_and_flags[224];
    std::shared_ptr<void> info;
    unsigned char scheduling[16];
};
static_assert(sizeof(Behavior) == 320 && offsetof(Behavior, info) == 288);

inline void check_scan(const Behavior &b) {
    if (b.in_out_final && !b.in_out)
        throw std::runtime_error("C++ table finalizer requires an input function");
    if (!b.bind || (!b.scan && !b.in_out))
        throw std::runtime_error("missing C++ table bind or scan callback");
}

struct Bound {
    Behavior callbacks;
    Names path;
    std::string empty, extra;
    Types arguments;
    uint64_t positional;
    Names keywords;
    LogicalType result;
    std::shared_ptr<const void> definition;

    explicit Bound(const Function &fn)
        : callbacks(at<Behavior>(fn.definition.get(), behavior_offset)),
          path{"system", "main", fn.name}, extra(at<std::string>(fn.definition.get(), 40)),
          positional(fn.table.base.positional), definition(fn.definition) {}
};
static_assert(sizeof(Bound) == 488 && offsetof(Bound, definition) == 472);

// An extension can use find(), contains() or at(), as well as iterating
// the named arguments. Its libstdc++ index uses the cached, case-folded
// Jenkins one-at-a-time hash, so the functor must not be noexcept.
inline unsigned char fold(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

struct Hash {
    size_t operator()(const std::string &name) const {
        uint32_t h = 0;
        for (unsigned char c : name) {
            h = (h + fold(c)) * 1025u;
            h ^= h >> 6;
        }
        h *= 9u;
        return (h ^ (h >> 11)) * 32769u;
    }
};
struct Equal {
    bool operator()(const std::string &a, const std::string &b) const {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                          [](char x, char y) { return fold(x) == fold(y); });
    }
};
struct Named {
    std::vector<std::pair<std::string, Value>> values;
    std::unordered_map<std::string, uint64_t, Hash, Equal> index;
};
static_assert(sizeof(Named) == 80);

// A plain table call has no input plan, sample, alias or ordinality.
struct TableRef {
    virtual ~TableRef() = default;
    virtual std::string render() const { throw std::runtime_error("unsupported table SQL rendering"); }
    virtual bool equals(const TableRef &) const { throw std::runtime_error("unsupported table reference comparison"); }
    virtual Owned copy() { throw std::runtime_error("unsupported table reference copy"); }
    virtual void serialize(void *) const { throw std::runtime_error("unsupported table serialization"); }

    uint8_t kind = 5;
    std::string alias;
    void *sample = nullptr;
    uint32_t offset = UINT32_MAX, length = 0;
    std::shared_ptr<void> dependency;
    Names aliases;
    void *expression = nullptr;
    std::shared_ptr<void> info;
    void *subquery = nullptr;
    uint8_t ordinality = 0;
};
struct BindInput {
    std::vector<Value> &args;
    Named &named;
    Types &input_types;
    Names &input_names;
    void *info;
    void *binder;
    Bound &function;
    TableRef &ref;
    void *plan = nullptr, *multi_file = nullptr;
};
static_assert(sizeof(BindInput) == 80 && sizeof(TableRef) == 144);

struct ColumnIndex {
    bool has_index = true;
    uint64_t index;
    std::string field;
    LogicalType type;
    uint8_t full_read = 1;
    std::vector<ColumnIndex> children;
    explicit ColumnIndex(uint64_t i) : index(i) {}
};
struct InitInput {
    State *bind;
    std::vector<uint64_t> ids;
    std::vector<ColumnIndex> indexes;
    std::vector<uint64_t> projection;
    void *filters = nullptr, *sample = nullptr, *op = nullptr, *multi_file = nullptr;
    InitInput(State *state, size_t count) : bind(state) {
        for (size_t i = 0; i < count; ++i) {
            ids.push_back(i);
            indexes.emplace_back(i);
        }
    }
};
static_assert(sizeof(ColumnIndex) == 88 && sizeof(InitInput) == 112);

struct AsyncResult {
    uint8_t status = 1; // implicit: an empty chunk ends the scan
    std::vector<Owned> tasks;
    uint8_t pool = 0;
};
struct ScanInput {
    State *bind, *local, *global;
    AsyncResult result{};
    uint8_t mode = 0; // synchronous
    void *interrupt = nullptr;
};
static_assert(sizeof(ScanInput) == 80 && offsetof(ScanInput, mode) == 64);
}
