#pragma once
#include "catalog.hpp"
#include "table_callbacks.hpp"
#include <optional>

namespace ibcpp {
bool capture_copy(Module &, uint8_t kind, const std::string &name, void *info);
void publish_copies(Module &);
}

namespace ibcpp::copy {
using tables::Owned;
using tables::State;
using tables::Types;
using Columns = std::vector<std::string>;
using Options = Names<std::vector<Value>>;

// The host supplies bound scalar options and a resolved file name. Neither
// direction has parsed expressions or a query tree in the native COPY ABI.
struct Info {
    virtual ~Info() = default;
    virtual void serialize(void *) const { throw std::runtime_error("cannot serialize C++ COPY info"); }
    uint8_t kind = 2;
    Columns selected;
    bool from = false;
    std::string format;
    bool auto_format = false;
    Owned path_expr;
    std::string path;
    Names<Owned> parsed;
    Options options;
    Owned query;
    Columns qualified{"main", ""};
    std::string empty;
};
static_assert(sizeof(Info) == 304);

struct WriteInput {
    const Info &info;
    std::shared_ptr<void> data;
    std::string extension;
};
struct ReadInput {
    const Info &info;
    void *table;
};
struct Option {
    LogicalType type;
    int mode;
};
struct OptionsInput {
    Names<Option> &options;
};
struct SelectInput {
    void *client;
    Options &options;
    std::vector<std::unique_ptr<void, Destroy>> columns;
    uint8_t mode = 0; // COPY_TO_FILE
};

// CreateCopyFunctionInfo embeds its CopyFunction at the end of CreateInfo.
// Use its virtual Copy for ownership, including a private mutable table
// declaration for each FROM bind. Never retain the loader's object.
inline constexpr size_t callbacks = 320 + 128;
struct Format {
    void *plan;
    decltype(SelectInput::columns) (*select)(SelectInput &);
    Owned (*bind)(void *, WriteInput &, const Columns &, const Types &);
    void (*options)(void *, OptionsInput &);
    Owned (*local)(void *, State *);
    Owned (*global)(void *, State *, const std::string &);
    void *statistics;
    void (*sink)(void *, State *, State *, State *, void *);
    void (*combine)(void *, State *, State *, State *);
    void (*finalize)(void *, State *, State *);
    int (*mode)(bool, bool);
    void (*init_operator)(State *, const void *);
    void *propagate;
    // Non-trivial unique_ptr<ColumnDataCollection> passed indirectly. The
    // caller destroys the argument unless the callback takes ownership.
    Owned (*prepare)(void *, State *, State *, void *);
    void (*flush)(void *, State *, State *, State *);
    void *file_size;
    std::optional<uint64_t> (*batch_size)(void *, State *);
    void *serialize, *deserialize;
    Owned (*read)(void *, ReadInput &, Columns &, Types &);
    std::byte table[496];
    std::string extension;
    std::shared_ptr<void> data;

    bool ordinary() const { return local && sink && combine; }

    const char *write_error() const { return plan ? nullptr : writer_error(); }
    const char *writer_error() const {
        if (bool(prepare) != bool(flush)) return "incomplete C++ COPY TO prepare/flush pair";
        if (bind && global && finalize && (prepare || ordinary())) return nullptr;
        return "missing C++ COPY TO callbacks";
    }
};
void validate_options(Info &, const Format &, void *client);
static_assert(offsetof(Format, read) == 152 && offsetof(Format, table) == 160 && sizeof(Format) == 704);
}
