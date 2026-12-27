#include "copy.hpp"
#include "aliases.hpp"
#include "casts.hpp"
#include "catalog.hpp"
#include "connection.hpp"
#include "context.hpp"
#include "paths.hpp"
#include "table_callbacks.hpp"
#include "vectors.hpp"
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace ibcpp {
namespace {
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
    void *path_expr = nullptr;
    std::string path;
    Names<Owned> parsed;
    Options options;
    void *query = nullptr;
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
constexpr size_t callbacks = 320 + 128;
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
    void *mode, *init_operator, *propagate, *prepare, *flush, *file_size, *batch_size, *serialize, *deserialize;
    Owned (*read)(void *, ReadInput &, Columns &, Types &);
    std::byte table[496];
    std::string extension;
    std::shared_ptr<void> data;

    const char *write_error() const {
        if (plan) return "C++ COPY TO requires a plan rewrite";
        if (init_operator) return "C++ COPY TO requires a physical operator";
        if (bind && local && global && sink && combine && finalize) return nullptr;
        if (prepare || flush) return "C++ COPY TO requires a prepared batch writer";
        return "missing C++ COPY TO callbacks";
    }
};
static_assert(offsetof(Format, read) == 152 && offsetof(Format, table) == 160 && sizeof(Format) == 704);

Owned clone(const void *info) {
    using Copy = Owned (*)(const void *);
    auto result = at<Copy>(at<void *>(info), 3 * sizeof(void *))(info);
    if (!result || at<uint8_t>(result.get(), 9) != 29) throw std::runtime_error("invalid C++ COPY declaration");
    return result;
}

void bind_options(Info &info, const Format &format, const ib_copy &spec, void *client) {
    Names<Option> declared;
    if (format.options) {
        OptionsInput input{declared};
        format.options(client, input);
    }
    Module types;
    for (size_t i = 0; i < spec.option_count; ++i) {
        const auto &field = spec.options[i];
        std::string name(field.name);
        auto value = make_value(types, spec.values[i]);
        if (format.options) {
            auto it = declared.find(name);
            if (it == declared.end()) throw std::runtime_error("unknown C++ COPY option " + name);
            auto &option = it->second;
            if (option.mode != 2 && option.mode != int(info.from))
                throw std::runtime_error("C++ COPY option unavailable for this direction: " + name);
            if (!is_any(option.type) && option.type.id() != 101 && !(value.type == option.type)) {
                // Only the closed set of type names can enter the query.
                auto tag = read_type(types, &option.type);
                Query q("select cast(? as " + sql_name(types, tag) + ")", {value}, false);
                if (q.count() != 1 || q.types.size() != 1 || !(q.types[0] == option.type))
                    throw std::runtime_error("C++ COPY option type mismatch: " + name);
                value = q.value(0, 0);
            }
        }
        if (value.is_null || !info.options.emplace(name, std::vector<Value>{value}).second)
            throw std::runtime_error("null or duplicate C++ COPY option: " + name);
    }
}

// A writer may require exclusive creation or derive metadata from the
// basename. Give it the exact filename inside a private sibling directory.
// Only single-file formats can publish their result with one atomic rename.
namespace fs = std::filesystem;
struct StagedFile {
    fs::path destination, staged;
    std::string directory;

    ~StagedFile() {
        std::error_code ignored;
        if (!directory.empty()) fs::remove_all(directory, ignored);
    }

    static fs::file_status check(const fs::path &path) {
        auto status = fs::symlink_status(path);
        if (status.type() != fs::file_type::not_found && !fs::is_regular_file(status))
            throw std::runtime_error("C++ COPY TO requires a regular file");
        return status;
    }

    std::string prepare(const std::string &path) {
        auto local = paths::local(path);
        if (local.empty() || local == "-" || local.find(':') < local.find('/') ||
            local.compare(0, 2, "//") == 0 || local.compare(0, 4, "/vsi") == 0)
            throw std::runtime_error("C++ COPY TO requires a local file");
        destination = fs::absolute(local);
        if (!destination.has_filename()) throw std::runtime_error("missing C++ COPY TO filename");
        check(destination);
        auto pattern = (destination.parent_path() / ".iceblood-copy-XXXXXX").string();
        if (!::mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "cannot stage C++ COPY TO");
        directory.swap(pattern);
        staged = fs::path(directory) / destination.filename();
        return staged.string();
    }

    void publish() {
        auto output = fs::symlink_status(staged);
        if (!fs::is_regular_file(output) || fs::hard_link_count(staged) != 1)
            throw std::runtime_error("C++ COPY TO did not produce a private regular file");
        for (auto &entry : fs::directory_iterator(directory))
            if (entry.path() != staged) throw std::runtime_error("multi-file C++ COPY TO is unsupported");
        auto old = check(destination);
        // Replacing a private file must not broaden its access permissions.
        if (fs::exists(old)) fs::permissions(staged, output.permissions() & old.permissions());
        fs::rename(staged, destination);
    }
};

struct Cursor {
    Module &module;
    Context context;
    const Format &format;
    Info info;
    std::vector<uint64_t> tags;
    Types types;
    Columns names;
    std::vector<size_t> projection;
    StagedFile file; // Outlives every callback that can hold an open handle.
    Owned reader, bind, global, local;
    tables::Scan scan = nullptr;
    std::unique_ptr<Chunk> output;
    size_t offset = 0;
    bool eof = false, finished = false;

    explicit Cursor(const Function &fn)
        : module(*fn.module), context(module), format(at<Format>(fn.definition.get(), callbacks)) {}

    ~Cursor() {
        if (!finished) context.fail("C++ COPY canceled");
    }

    void open(const Function &fn, const ib_copy &spec) {
        info.from = spec.from;
        info.path = spec.path;
        info.format = fn.name;
        if (info.from) {
            if (!format.read) throw std::runtime_error("missing C++ COPY FROM callback");
        } else if (auto error = format.write_error()) throw std::runtime_error(error);
        bind_options(info, format, spec, context.client());

        // Nested IDs refer only to this COPY schema. Materialize each
        // logical type while the borrowed descriptor array is still live.
        Module schema;
        const auto &s = spec.schema;
        if (s.type_count) schema.shapes.assign(s.types, s.types + s.type_count);
        for (size_t i = 0; i < s.count; ++i) {
            tags.push_back(s.columns[i].type);
            types.push_back(make_type(schema, tags.back()));
            names.emplace_back(s.columns[i].name);
        }
        if (info.from) {
            reader = clone(fn.definition.get());
            auto &table = at<Format>(reader.get(), callbacks).table;
            ReadInput input{info, table};
            info.selected = names;
            auto expected = types;
            bind = format.read(context.client(), input, names, expected);
            if (types != expected || names.size() != types.size())
                throw std::runtime_error("C++ COPY FROM changed the target schema");
            const auto &tf = at<tables::Behavior>(table, tables::behavior_offset);
            scan = tf.scan;
            if (!scan) throw std::runtime_error("missing C++ COPY FROM scan callback");
            if (tf.global) {
                tables::InitInput init(bind.get(), types.size());
                global = tf.global(context.client(), init);
            }
            if (tf.local) {
                tables::InitInput init(bind.get(), types.size());
                local = tf.local(context.execution(), init, global.get());
            }
            return;
        }
        if (format.select) project(*fn.module);
        Names<size_t> seen;
        for (auto &name : names) {
            auto &suffix = seen[name];
            if (suffix) {
                auto base = name;
                do { name = base + "_" + std::to_string(suffix++); } while (seen.count(name));
            }
            seen[name] = 1;
        }
        info.path = file.prepare(info.path);
        WriteInput input{info, format.data, format.extension};
        bind = format.bind(context.client(), input, names, types);
        if (!bind) throw std::runtime_error("null C++ COPY TO bind data");
        global = format.global(context.client(), bind.get(), info.path);
        if (!global) throw std::runtime_error("null C++ COPY TO global state");
        local = format.local(context.execution(), bind.get());
        if (!local) throw std::runtime_error("null C++ COPY TO local state");
    }

    void project(const Module &m) {
        SelectInput input{context.client(), info.options, {}};
        for (size_t i = 0; i < names.size(); ++i)
            input.columns.push_back(make_column_ref(m, types[i], i, names[i]));
        auto result = format.select(input);
        if (result.empty()) return;
        Columns labels;
        Types selected;
        for (auto &expr : result) {
            auto *p = expr.get();
            if (!p || at<uint8_t>(p, 9) != 28 || at<uint64_t>(p, 72) || at<uint64_t>(p, 88))
                throw std::runtime_error("unsupported C++ COPY TO projection");
            auto index = at<uint64_t>(p, 80);
            if (index >= types.size() || !(types[index] == expression_type(p)))
                throw std::runtime_error("invalid C++ COPY TO column reference");
            projection.push_back(index);
            labels.push_back(at<std::string>(p, 16));
            selected.push_back(types[index]);
        }
        names.swap(labels);
        types.swap(selected);
    }

    void write(ib_call &call) {
        if (call.argc != tags.size()) throw std::runtime_error("C++ COPY TO column count changed");
        for (size_t i = 0; i < tags.size(); ++i)
            if (call.args[i].type != tags[i]) throw std::runtime_error("C++ COPY TO column type changed");
        std::vector<ib_vector> columns;
        for (auto i : projection) columns.push_back(call.args[i]);
        Chunk chunk(module, columns.empty() ? call.args : columns.data(), types.size(), call.count, 0, 0, &types);
        format.sink(context.execution(), bind.get(), global.get(), local.get(), chunk.chunk());
    }

    void read(ib_call &call) {
        if (eof) {
            call.count = 0;
            return;
        }
        if (!output || offset == output->size()) {
            output.reset();
            output = std::make_unique<Chunk>(module, tags, 0, &types);
            offset = 0;
            tables::ScanInput input{bind.get(), local.get(), global.get()};
            scan(context.client(), input, output->chunk());
            const auto status = input.result.status;
            if (input.mode || !input.result.tasks.empty() || status == 4)
                throw std::runtime_error("asynchronous C++ COPY FROM is unsupported");
            auto n = output->size();
            if (n > 2048 || !status || status > 3 || (status == 2 && !n) || (status == 3 && n))
                throw std::runtime_error("invalid C++ COPY FROM scan result");
            eof = !n;
        }
        call.count = std::min(call.count, output->size() - offset);
        if (call.count) output->copy(call, call.count, 0, offset);
        offset += call.count;
    }

    void finish() {
        if (!info.from) {
            format.combine(context.execution(), bind.get(), global.get(), local.get());
            local.reset();
            format.finalize(context.client(), bind.get(), global.get());
            global.reset();
            bind.reset();
            file.publish();
        }
        finished = true;
    }
};

int32_t start(ib_call *call) {
    std::unique_ptr<Cursor> cursor;
    auto status = guarded(call, [&] {
        const auto &fn = *static_cast<Function *>(call->user);
        cursor = std::make_unique<Cursor>(fn);
        cursor->open(fn, *static_cast<const ib_copy *>(call->other));
        *static_cast<Cursor **>(call->state) = cursor.release();
    });
    if (cursor) cursor->context.fail(call->error);
    return status;
}

template<bool finish> int32_t step(ib_call *call) {
    auto &cursor = **static_cast<Cursor **>(call->state);
    auto status = guarded(call, [&] {
        if (cursor.finished) throw std::runtime_error("C++ COPY already finalized");
        if (finish) cursor.finish();
        else if (cursor.info.from) cursor.read(*call);
        else cursor.write(*call);
    });
    if (!status) cursor.context.fail(call->error);
    return status;
}

int32_t close_cursor(ib_call *call) {
    delete std::exchange(*static_cast<Cursor **>(call->state), nullptr);
    return 1;
}

using Registry = Names<std::shared_ptr<const void>>;
}

bool capture_copy(Module &m, uint8_t kind, const std::string &name, void *info) {
    if (kind != 29) return false;
    if (name.empty() || name.size() > 4095 || (name[0] >= '0' && name[0] <= '9') ||
        name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos)
        return false;
    if (!m.copy_state) m.copy_state = std::make_shared<Registry>();
    auto &formats = *static_cast<Registry *>(m.copy_state.get());
    if (formats.count(name)) {
        auto conflict = at<uint8_t>(info, 10);
        if (conflict == 1) return true;
        if (conflict != 2) throw std::runtime_error("duplicate C++ COPY format: " + name);
    }
    formats[name] = clone(info);
    return true;
}

void publish_copies(Module &m) {
    if (!m.copy_state) return;
    for (auto &[name, definition] : *static_cast<Registry *>(m.copy_state.get())) {
        auto key = type_key(name);
        if (key == "parquet" || key == "csv" || key == "json" || key == "geojson" || key == "geojsonl" || key == "blob") {
            m.skip(name, "COPY format belongs to Iceblood");
            continue;
        }
        const auto &format = at<Format>(definition.get(), callbacks);
        if (auto error = format.write_error()) {
            if (!format.read || format.plan || format.bind || format.sink || format.prepare) m.skip(name, error);
            if (!format.read) continue;
        }
        auto fn = std::make_unique<Function>();
        fn->module = &m;
        fn->name = name;
        fn->definition = definition;
        fn->desc.kind = IB_COPY;
        fn->desc.state_size = sizeof(Cursor *);
        fn->desc.init = start;
        fn->desc.update = step<false>;
        fn->desc.finalize = step<true>;
        fn->desc.destroy = close_cursor;
        m.add(std::move(fn));
    }
}
}
