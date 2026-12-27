#include "copy.hpp"
#include "copy_rewrite.hpp"
#include "copy_remote.hpp"
#include "copy_lake.hpp"
#include "casts.hpp"
#include "config_services.hpp"
#include "connection.hpp"
#include "context.hpp"
#include "paths.hpp"
#include "vectors.hpp"
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <system_error>
#include <unordered_set>
#include <variant>

namespace ibcpp {
namespace copy {
void validate_options(Info &info, const Format &format, void *client) {
    Names<Option> declared;
    if (format.options) {
        OptionsInput input{declared};
        format.options(client, input);
    }
    Module types;
    for (auto &[name, values] : info.options) {
        if (values.size() != 1 || values.front().is_null)
            throw std::runtime_error("expected one non-null C++ COPY option: " + name);
        auto &value = values.front();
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
        if (value.is_null) throw std::runtime_error("null C++ COPY option: " + name);
    }
}
}

namespace {
using namespace copy;

Owned clone(const void *info) {
    using Copy = Owned (*)(const void *);
    auto result = at<Copy>(at<void *>(info), 3 * sizeof(void *))(info);
    if (!result || at<uint8_t>(result.get(), 9) != 29) throw std::runtime_error("invalid C++ COPY declaration");
    return result;
}

void bind_options(Info &info, const Format &format, const ib_copy &spec, void *client, const Remote *remote) {
    Module types;
    for (size_t i = 0; i < spec.option_count; ++i) {
        const auto &field = spec.options[i];
        std::string name(field.name);
        auto value = make_value(types, spec.values[i]);
        if (value.is_null || !info.options.emplace(name, std::vector<Value>{value}).second)
            throw std::runtime_error("null or duplicate C++ COPY option: " + name);
    }
    if (remote) remote->bind(types, info, client);
    else validate_options(info, format, client);
}

// A writer may require exclusive creation or derive metadata from the
// basename. Give it the exact filename inside a private sibling directory.
// A dataset must produce one new file or directory under the staging root.
// Never replace an existing dataset, even if it appeared during the write.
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

    static fs::path target(const std::string &path) {
        auto local = paths::local(path);
        if (local.empty() || local == "-" || local.find(':') < local.find('/') ||
            local.compare(0, 2, "//") == 0 || local.compare(0, 4, "/vsi") == 0)
            throw std::runtime_error("C++ COPY TO requires a local file");
        auto destination = fs::absolute(local);
        if (!destination.has_filename()) throw std::runtime_error("missing C++ COPY TO filename");
        check(destination);
        return destination;
    }

    std::string prepare(const std::string &path) {
        destination = target(path);
        auto pattern = (destination.parent_path() / ".iceblood-copy-XXXXXX").string();
        if (!::mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "cannot stage C++ COPY TO");
        directory.swap(pattern);
        staged = fs::path(directory) / destination.filename();
        return staged.string();
    }

    static void check_file(const fs::path &path) {
        if (!fs::is_regular_file(fs::symlink_status(path)) || fs::hard_link_count(path) != 1)
            throw std::runtime_error("C++ COPY TO did not produce a private regular file");
    }

    void publish(bool exclusive) {
        auto output = fs::symlink_status(staged);
        if (exclusive && fs::is_directory(output)) {
            if (fs::is_empty(staged)) throw std::runtime_error("empty C++ COPY TO dataset");
            for (auto &entry : fs::recursive_directory_iterator(staged))
                if (!fs::is_directory(entry.symlink_status())) check_file(entry.path());
        } else check_file(staged);
        for (auto &entry : fs::directory_iterator(directory))
            if (entry.path() != staged) throw std::runtime_error("multi-file C++ COPY TO is unsupported");
        if (exclusive) {
            if (::renameat2(AT_FDCWD, staged.c_str(), AT_FDCWD, destination.c_str(), RENAME_NOREPLACE))
                throw std::system_error(errno, std::generic_category(), "cannot publish C++ COPY TO dataset");
            return;
        }
        auto old = check(destination);
        // Replacing a private file must not broaden its access permissions.
        if (fs::exists(old)) fs::permissions(staged, output.permissions() & old.permissions());
        fs::rename(staged, destination);
    }
};

// The package scans an immutable, in-memory ColumnDataCollection. Each
// vector is a page of 2048 lanes followed by its validity bitmap. A
// variable-length child may span pages; child indexes refer to the first.
// Only shared owners have private trailing storage: the package can move
// the collection out of prepare() and destroy it with its own destructor.
using Index = std::optional<uint64_t>;
struct Block {
    uint32_t size, capacity;
    std::shared_ptr<void> handle;
    std::weak_ptr<void> weak;
};
struct Pages {
    uint8_t kind = 1; // IN_MEMORY_ALLOCATOR
    Allocator *alloc = allocator();
    std::vector<Block> blocks;
    std::vector<void *> external;
    bool shared = false;
    std::mutex lock;
    uint64_t bytes = 0;
    Index partition;
    std::byte unmanaged[48]{}; // No database or result set attached.
    std::vector<std::unique_ptr<uint64_t[]>> pages;

    uint64_t *allocate(size_t words) {
        auto size = static_cast<uint32_t>(words * 8);
        bytes += size;
        blocks.push_back({size, size, {}, {}});
        return pages.emplace_back(std::make_unique<uint64_t[]>(words)).get();
    }
};
struct StringBlock {
    Allocator *alloc = allocator();
    std::unique_ptr<char[]> data;
    uint64_t size, used, capacity;
    StringBlock *next = nullptr, *previous = nullptr;
    explicit StringBlock(uint64_t n) : data(new char[n]), size(n), used(n), capacity(n) {}
};
static_assert(sizeof(StringBlock) == 56);
struct Heap {
    Allocator *alloc = allocator();
    uint64_t capacity = 2048;
    StringBlock *head = nullptr, *tail = nullptr;
    Allocator arena = *alloc;
    uint64_t bytes = 0;
    std::vector<std::unique_ptr<StringBlock>> blocks;

    // A scan can retain this heap after the input vectors and collection
    // are released. SizeInBytes walks the arena chain, AllocationSize reads
    // its cached byte count.
    void copy_strings(uint64_t *lanes, const uint64_t *validity, uint64_t count) {
        auto length = [&](uint64_t i) {
            return ((validity[i / 64] >> (i % 64)) & 1) ? static_cast<uint32_t>(lanes[2 * i]) : 0U;
        };
        uint64_t total = 0;
        for (uint64_t i = 0; i < count; ++i)
            if (auto n = length(i); n > 12) total += n;
        if (!total) return;
        auto block = blocks.emplace_back(std::make_unique<StringBlock>(total)).get();
        block->next = head;
        if (head) head->previous = block;
        else tail = block;
        head = block;
        bytes += total;
        auto out = block->data.get();
        for (uint64_t i = 0; i < count; ++i) {
            auto n = length(i);
            if (n <= 12) continue;
            auto &address = lanes[2 * i + 1];
            std::memcpy(out, reinterpret_cast<const char *>(address), n);
            address = reinterpret_cast<uintptr_t>(out);
            out += n;
        }
    }
};
struct Page {
    void *data = nullptr; // In-memory block ID and offset encode the pointer.
    uint16_t count = 0;
    std::vector<void *> swizzles;
    uint64_t children = UINT64_MAX, next = UINT64_MAX;
};
struct Chunk200 {
    std::vector<uint64_t> columns;
    std::unordered_set<uint32_t> blocks;
    uint16_t count;
    Index bytes;
};
struct Chunk201 {
    std::vector<uint64_t> columns, sizes;
    std::unordered_set<uint32_t> blocks;
    uint16_t count;
    Index bytes;
};
static_assert(sizeof(Block) == 40 && sizeof(Page) == 56 && sizeof(Index) == 16);
static_assert(sizeof(Chunk200) == 104 && sizeof(Chunk201) == 128);

template<class Meta> struct Segment {
    std::shared_ptr<Pages> storage;
    uint64_t bytes = 0, previous = 0;
    Types types;
    uint64_t count = 0;
    std::vector<Meta> chunks;
    std::vector<Page> pages;
    std::vector<uint64_t> children;
    std::shared_ptr<Heap> heap = std::make_shared<Heap>();

    uint64_t append_column(const void *column) {
        const auto view = flat_column(column);
        const auto first = pages.size();
        constexpr uint64_t capacity = 2048;
        const auto words = view.width * capacity / 8;
        // Even an empty LIST has a child index, with zero entries.
        for (uint64_t offset = 0; !offset || offset < view.count; offset += capacity) {
            auto n = std::min(capacity, view.count - offset);
            if (offset) pages.back().next = pages.size();
            auto &page = pages.emplace_back();
            auto lanes = storage->allocate(words + capacity / 64);
            page.data = lanes;
            page.count = n;
            if (n && view.width)
                std::memcpy(lanes, static_cast<const char *>(view.data) + offset * view.width, n * view.width);
            std::fill_n(lanes + words, capacity / 64, UINT64_MAX);
            if (n && view.validity)
                std::copy_n(view.validity + offset / 64, (n + 63) / 64, lanes + words);
            if (at<LogicalType>(column).physical() == 200) heap->copy_strings(lanes, lanes + words, n);
        }
        if (!view.children.empty()) {
            auto base = children.size();
            pages[first].children = base;
            children.resize(base + view.children.size());
            for (size_t i = 0; i < view.children.size(); ++i)
                children[base + i] = append_column(view.children[i]);
        }
        return first;
    }

    void append(Chunk &input) {
        auto &chunk = chunks.emplace_back();
        chunk.count = input.size();
        previous = bytes;
        for (size_t col = 0; col < types.size(); ++col) {
            chunk.columns.push_back(append_column(input.vector(col)));
            auto total = storage->bytes + heap->bytes;
            if constexpr (std::is_same_v<Meta, Chunk201>) chunk.sizes.push_back(total - bytes);
            bytes = total;
        }
        chunk.bytes = bytes - previous;
        count += chunk.count;
    }
};
template<class Meta> struct Collection {
    std::shared_ptr<Pages> storage = std::make_shared<Pages>();
    Types types;
    uint64_t count = 0;
    std::vector<std::unique_ptr<Segment<Meta>>> segments;
    std::vector<void *> append_functions;
    bool sealed = true;
    Index partition;

    explicit Collection(const Types &schema) : types(schema) {
        auto &segment = segments.emplace_back(std::make_unique<Segment<Meta>>());
        segment->storage = storage;
        segment->types = types;
    }
};
static_assert(sizeof(Segment<Chunk200>) == 152 && sizeof(Collection<Chunk201>) == 120);
using Pending = std::variant<std::unique_ptr<Collection<Chunk200>>, std::unique_ptr<Collection<Chunk201>>>;

// initialize_operator can retain a read-only reference to the COPY node.
// Preserve its result, input schema, staged path and single-file settings.
// 2.0.1 added query columns, partition statistics and batch rotation.
struct PartitionInfo {
    bool index = false;
    Index size;
    std::vector<uint64_t> columns;
};

struct Physical {
    virtual ~Physical() = default;
    virtual std::string name() const { return kind == 16 ? "BATCH_COPY_TO_FILE" : "COPY_TO_FILE"; }
    // Keep every slot of the 2.0 physical ABI. A package can inspect
    // scheduling metadata, but cannot execute a second physical pipeline.
    [[noreturn]] static void unsupported() {
        throw std::runtime_error("unsupported C++ COPY physical operator operation");
    }
    virtual void parameters() const { unsupported(); }
    virtual void render() const { unsupported(); }
    virtual void get_children() const { unsupported(); }
    virtual bool equals(const Physical &) const { return false; }
    virtual void output_chunk() const { unsupported(); }
    virtual void verify() { unsupported(); }
    virtual void operator_state() const { unsupported(); }
    virtual void global_operator_state() const { unsupported(); }
    virtual void reset_operator() const { unsupported(); }
    virtual void execute() const { unsupported(); }
    virtual void final_execute() const { unsupported(); }
    virtual void finalize_operator() const { unsupported(); }
    virtual bool parallel_operator() const { return false; }
    virtual uint8_t external_input() const { return kind == 16; }
    virtual uint8_t external_input_cost() const { return 0; }
    virtual uint8_t consumption() const { return 0; }
    virtual bool needs_final_execute() const { return false; }
    virtual bool needs_finalize() const { return false; }
    virtual uint8_t order() const { return 1; }
    virtual void local_source() const { unsupported(); }
    virtual void global_source() const { unsupported(); }
    virtual void partitioned_source() const { unsupported(); }
    virtual void get_data() const { unsupported(); }
    virtual void partition_data() const { unsupported(); }
    virtual bool is_source() const { return true; }
    virtual bool parallel_source() const { return false; }
    virtual bool source_tasks() const { return false; }
    virtual uint8_t source_parallelism() const { return 0; }
    virtual bool supports_partitioning(const PartitionInfo &info) const { return !info.index && info.columns.empty(); }
    virtual uint8_t source_order() const { return 1; }
    virtual void progress() const { unsupported(); }
    virtual void source_finished() const { unsupported(); }
    virtual void sink_progress() const { unsupported(); }
    virtual void sink_rows() const { unsupported(); }
    virtual void combine() const { unsupported(); }
    virtual void prepare_finalize() const { unsupported(); }
    virtual void finalize() const { unsupported(); }
    virtual void next_batch() const { unsupported(); }
    virtual void update_batch_index() const { unsupported(); }
    virtual void local_sink() const { unsupported(); }
    virtual void global_sink() const { unsupported(); }
    virtual bool is_sink() const { return true; }
    virtual bool parallel_sink() const { return true; }
    virtual PartitionInfo required() const { return {}; }
    virtual bool sink_order_dependent() const { return kind == 15; }
    virtual void sources() const { unsupported(); }
    virtual void build_pipelines() { unsupported(); }

    void *arena = nullptr, *head = nullptr, *tail = nullptr;
    uint64_t children = 0;
    uint8_t kind;
    Types result;
    uint64_t estimate = 1;
    void *sink = nullptr, *op = nullptr;
    std::mutex lock;
    alignas(8) std::byte function[128 + sizeof(Format)];
    State *bind;

    Physical(const Module &module, const Format &format, State *state, bool batch)
        : kind(batch ? 16 : 15), result{make_type(module, IB_BIGINT)}, bind(state) {
        // Borrow the registered function, including its polymorphic base.
        std::memcpy(function, reinterpret_cast<const std::byte *>(&format) - 128, sizeof(function));
    }
};
static_assert(sizeof(Physical) == 984);
struct Ordinary {
    Columns names;
    Types types;
    std::string path;
    std::vector<void *> pattern;
    std::string extension;
    bool parallel = false, per_thread = false;
    Index size, bytes, batches, file_bytes;
    bool temporary = false;
    uint8_t overwrite = 0, result = 0;
    bool write_empty_200 = true;
};
struct Partitions {
    std::vector<uint64_t> columns;
    bool partitioned = false, write_columns = true, hive = true;
    void *expression = nullptr;
};
struct BatchOutput {
    std::string path;
    bool temporary = false;
    uint8_t result = 0;
    bool write_empty_200 = true;
};
// In 2.0.0 write_empty_file occupies the byte after the result mode.
struct Regular200 : Physical {
    using Physical::Physical;
    Ordinary output;
    bool parallel_sink() const override { return output.parallel; }
    Partitions partitions;
    std::vector<void *> order;
};
struct Regular201 : Physical {
    using Physical::Physical;
    Ordinary output;
    bool parallel_sink() const override { return output.parallel; }
    Columns names;
    Types types;
    bool write_empty = true;
    Partitions partitions;
    std::vector<void *> statistics, order;
};
struct Batch200 : Physical {
    using Physical::Physical;
    BatchOutput output;
    PartitionInfo required() const override { return {true, size.value_or(122880), {}}; }
    Index size, bytes;
};
struct Batch201 : Physical {
    using Physical::Physical;
    BatchOutput output;
    PartitionInfo required() const override { return {true, size.value_or(122880), {}}; }
    Columns names;
    Types types;
    bool write_empty = true;
    Index size, bytes, batches, file_bytes;
    uint8_t overwrite = 0;
    std::vector<void *> pattern;
    std::string extension;
};
static_assert(sizeof(Ordinary) == 216 && sizeof(Partitions) == 40);

struct Cursor {
    Module &module;
    Context context;
    const Format &source;
    const Format *writer = nullptr;
    const Remote *remote = nullptr;
    Info info;
    std::vector<uint64_t> tags;
    Types types;
    Columns names;
    std::vector<size_t> projection;
    StagedFile file; // Outlives every callback that can hold an open handle.
    copy::Projection transform;
    copy::Plan plan;
    bool prepared = false;
    Index target;
    Pending pending;
    std::unique_ptr<Physical> physical;
    Owned reader, bind, global, local;
    tables::Scan scan = nullptr;
    std::unique_ptr<Chunk> output;
    size_t offset = 0;
    uint64_t buffered = 0;
    bool eof = false, finished = false, failed = false;

    explicit Cursor(const Function &fn)
        : module(*fn.module), context(module), source(at<Format>(fn.definition.get(), callbacks)) {}

    ~Cursor() {
        if (!finished) context.fail("C++ COPY canceled");
    }

    void open(const Function &fn, const ib_copy &spec) {
        info.from = spec.from;
        info.path = spec.path;
        info.format = fn.name;
        if (info.from) {
            if (!source.read) throw std::runtime_error("missing C++ COPY FROM callback");
        } else if (auto error = source.write_error()) throw std::runtime_error(error);
        if (!info.from) remote = static_cast<const Remote *>(fn.data.get());
        bind_options(info, source, spec, context.client(), remote);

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
            bind = source.read(context.client(), input, names, expected);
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
        if (!remote && !copy::open_lake(module, source, info, plan)) info.path = file.prepare(info.path);
        const auto &format = remote ? *remote->writer
                           : source.plan && !plan.lake ? copy::rewrite(module, context, source, info, names, types, transform, plan)
                           : source;
        // Direct MIINT writer calls bypass the paired-format planner, but
        // still expand orientation in their paths before opening files.
        if (file.destination.parent_path().string().find("{ORIENTATION}") != std::string::npos &&
            (plan.split || ((type_key(fn.name) == "_miint_fasta" || type_key(fn.name) == "_miint_fastq") &&
                            type_key(module.owner(module.copy_owners, fn.definition)) == "miint")))
            throw std::runtime_error("COPY TO requires {ORIENTATION} in the filename only");
        if (plan.exclusive && fs::exists(StagedFile::check(file.destination)))
            throw std::runtime_error("C++ COPY TO dataset destination must not exist");
        if (plan.stream) return;
        if (auto error = format.writer_error()) throw std::runtime_error(error);
        writer = &format;
        if (format.select && transform) throw std::runtime_error("unsupported chained C++ COPY TO projection");
        if (format.select) project(*fn.module);
        Names<size_t> seen;
        for (auto &name : names) {
            auto &suffix = seen[name];
            if (suffix) {
                if (remote) throw std::runtime_error("duplicate remote COPY column " + name);
                auto base = name;
                do { name = base + "_" + std::to_string(suffix++); } while (seen.count(name));
            }
            seen[name] = 1;
        }
        WriteInput input{info, format.data, format.extension};
        bind = format.bind(context.client(), input, names, types);
        if (!bind) throw std::runtime_error("null C++ COPY TO bind data");
        if (format.batch_size) target = format.batch_size(context.client(), bind.get());
        // The physical operator mode and the writer protocol are independent.
        // Regular and parallel operators also prefer prepare/flush when present.
        auto mode = format.mode ? format.mode(true, !format.ordinary()) : 0;
        prepared = bool(format.prepare);
        if (mode < 0 || mode > 2 || (mode == 2 && !format.prepare))
            throw std::runtime_error("invalid C++ COPY TO execution mode");
        global = format.global(context.client(), bind.get(), info.path);
        if (!global) throw std::runtime_error("null C++ COPY TO global state");
        if (format.init_operator) {
            if (module.version == "v2.0.1") init_operator<Regular201, Batch201>(mode, input.extension);
            else init_operator<Regular200, Batch200>(mode, input.extension);
            format.init_operator(global.get(), physical.get());
        }
        if (prepared && module.version == "v2.0.1") pending.emplace<1>();
        // A batch operator retains its local state through the last flush.
        if (mode == 2 && format.local) local = format.local(context.execution(), bind.get());
    }

    template<class Regular, class Batch> void init_operator(int mode, const std::string &extension) {
        if (mode == 2) {
            auto node = std::make_unique<Batch>(module, *writer, bind.get(), true);
            node->output.path = info.path;
            node->size = target;
            if constexpr (std::is_same_v<Batch, Batch201>) node->extension = extension;
            physical = std::move(node);
        } else {
            auto node = std::make_unique<Regular>(module, *writer, bind.get(), false);
            node->output.names = names;
            node->output.types = types;
            node->output.path = info.path;
            node->output.extension = extension;
            node->output.parallel = mode == 1;
            node->output.size = target;
            physical = std::move(node);
        }
    }

    void project(const Module &m) {
        SelectInput input{context.client(), info.options, {}};
        for (size_t i = 0; i < names.size(); ++i)
            input.columns.push_back(make_column_ref(m, types[i], i, names[i]));
        auto result = writer->select(input);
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
        if (plan.lake) plan.lake->rows += call.count;
        if (plan.stream) return plan.stream->write(call);
        std::vector<ib_vector> columns;
        for (auto i : projection) columns.push_back(call.args[i]);
        auto chunk = transform ? transform(call)
                               : std::make_unique<Chunk>(module, columns.empty() ? call.args : columns.data(),
                                                         types.size(), call.count, 0, 0, &types);
        if (!chunk || chunk->size() != call.count) throw std::runtime_error("invalid C++ COPY TO projection size");
        if (!call.count) return;
        if (!prepared) {
            // One local state per nonempty legacy batch. Sink chunks as
            // they arrive instead of materializing a second copy.
            if (!local) {
                local = writer->local(context.execution(), bind.get());
                if (!local) throw std::runtime_error("null C++ COPY TO local state");
            }
            writer->sink(context.execution(), bind.get(), global.get(), local.get(), chunk->chunk());
            buffered += call.count;
            if (!target || buffered >= *target) combine();
            return;
        }
        std::visit([&](auto &collection) {
            using Batch = typename std::decay_t<decltype(collection)>::element_type;
            if (!collection) collection = std::make_unique<Batch>(types);
            auto &segment = *collection->segments.front();
            segment.append(*chunk);
            collection->count = segment.count;
            // Desired row count is a hint, checked at vector boundaries.
            // Bound the pending collection even for large strings or lists.
            if (!target || segment.count >= *target || segment.bytes >= (64ULL << 20)) flush(collection);
        }, pending);
    }

    void combine() {
        if (!local) return;
        writer->combine(context.execution(), bind.get(), global.get(), local.get());
        local.reset();
        buffered = 0;
    }

    template<class Batch> void flush(std::unique_ptr<Batch> &pending_batch) {
        if (!pending_batch) return;
        auto input = std::move(pending_batch);
        auto batch = writer->prepare(context.client(), bind.get(), global.get(), &input);
        if (!batch) throw std::runtime_error("null C++ COPY TO prepared batch");
        writer->flush(context.client(), bind.get(), global.get(), batch.get());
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
            const auto before = private_query_attempts();
            if (plan.stream) {
                plan.stream->finish();
                plan.stream.reset();
            } else {
                if (prepared) std::visit([&](auto &batch) { flush(batch); }, pending);
                else combine();
                local.reset();
                // A provider can publish during finalize itself. Stop after
                // a blocked query in the last combine or flush, even when
                // the callback caught the exception.
                if (private_query_attempts() != before)
                    throw std::runtime_error("private DuckDB query execution is unsupported");
                writer->finalize(context.client(), bind.get(), global.get());
                global.reset();
                bind.reset();
                transform = {};
            }
            // The worker's normal post-dispatch check comes too late to
            // prevent publication if a callback swallowed the exception.
            if (private_query_attempts() != before)
                throw std::runtime_error("private DuckDB query execution is unsupported");
            if (plan.lake) plan.lake->commit();
            else if (plan.split) copy::publish_split(file.staged.string(), file.destination.string());
            else if (!remote) file.publish(plan.exclusive);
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
        if (cursor.failed) throw std::runtime_error("C++ COPY already failed");
        if (finish) cursor.finish();
        else {
            auto before = private_query_attempts();
            if (cursor.info.from) cursor.read(*call);
            else cursor.write(*call);
            if (private_query_attempts() != before)
                throw std::runtime_error("private DuckDB query execution is unsupported");
        }
    });
    if (!status) {
        cursor.failed = true;
        cursor.context.fail(call->error);
    }
    return status;
}

int32_t close_cursor(ib_call *call) {
    delete std::exchange(*static_cast<Cursor **>(call->state), nullptr);
    return 1;
}

using Registry = Names<std::shared_ptr<const void>>;
}

void copy::check_destination(const std::string &path) { StagedFile::target(path); }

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
    std::shared_ptr<const void> definition = clone(info);
    m.copy_owners.try_emplace(definition, m.owner());
    formats[name] = std::move(definition);
    return true;
}

void publish_copies(Module &m) {
    if (!m.copy_state) return;
    for (auto &[name, definition] : *static_cast<Registry *>(m.copy_state.get())) {
        RegistrationOwner registration(m, m.owner(m.copy_owners, definition));
        const auto &format = at<Format>(definition.get(), callbacks);
        auto remote = copy::remote_writer(m, name);
        if (auto error = remote ? remote->error() : format.plan ? copy::rewrite_error(m, name) : format.write_error()) {
            if (!format.read || format.plan || format.bind || format.sink || format.prepare) m.skip(name, error);
            if (!format.read) continue;
        }
        auto fn = std::make_unique<Function>();
        fn->module = &m;
        fn->name = name;
        fn->definition = definition;
        fn->data = std::move(remote);
        fn->desc.kind = IB_COPY;
        fn->desc.state_size = sizeof(Cursor *);
        fn->desc.init = start;
        fn->desc.update = step<false>;
        fn->desc.finalize = step<true>;
        fn->desc.destroy = close_cursor;
        m.add(std::move(fn));
    }
    copy::publish_rewrites(m);
}
}
