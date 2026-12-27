#include "copy_rewrite.hpp"
#include "copy_lake.hpp"
#include "copy_gff.hpp"
#include "aliases.hpp"
#include "constants.hpp"
#include "context.hpp"
#include "hooks.hpp"
#include "planning.hpp"
#include "registration.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <dlfcn.h>
#include <link.h>

namespace ibcpp::copy {
using Node = std::unique_ptr<void, Destroy>;
using Registry = Names<std::shared_ptr<const void>>;

const Format *lookup(Module &m, const std::string &name) {
    auto &registry = at<Registry>(m.copy_state.get());
    auto entry = registry.find(name);
    return entry == registry.end() ? nullptr : &at<Format>(entry->second.get(), callbacks);
}

[[noreturn]] void unsupported() { throw std::runtime_error("unsupported C++ COPY TO plan rewrite"); }

// The input is already materialized. A package may copy the statement and
// rebind it with a different format and options. Changing its query, result
// schema, destination or file count isn't a rewrite of the same stream.
struct Source {
    virtual ~Source() = default;
    virtual std::string render() const { unsupported(); }
    virtual bool equals(const void *) const { unsupported(); }
    virtual Node clone() const {
        validate();
        return Node(new Source);
    }
    virtual void serialize(void *) const { unsupported(); }

    uint8_t kind = 3; // BOUND_SUBQUERY_NODE
    std::vector<Node> modifiers;
    std::vector<std::pair<std::string, Node>> ctes;
    Names<uint64_t> index;
    void validate() const {
        if (kind != 3 || !modifiers.empty() || !ctes.empty() || !index.empty()) unsupported();
    }
};
static_assert(sizeof(Source) == 120);

struct Statement {
    virtual ~Statement() = default;
    virtual std::string render() const { unsupported(); }
    virtual Node clone() const {
        validate();
        return Node(new Statement(*info));
    }
    uint8_t kind = 10; // COPY_STATEMENT
    uint64_t location = 0;
    Names<uint64_t> parameters;
    bool anonymous = false;
    std::string sql;
    std::unique_ptr<Info> info = std::make_unique<Info>();

    explicit Statement(const Info &original) {
        info->format = original.format;
        info->path = original.path;
        info->options = original.options;
        info->query.reset(reinterpret_cast<tables::State *>(new Source));
    }
    void validate() const {
        Source source;
        if (kind != 10 || !parameters.empty() || anonymous || !sql.empty() || !info ||
            info->kind != 2 || info->from || info->auto_format || !info->selected.empty() ||
            info->path_expr || !info->parsed.empty() || info->qualified != Columns{"main", ""} ||
            !info->query || at<void *>(info->query.get()) != at<void *>(&source)) unsupported();
        at<Source>(info->query.get()).validate();
    }
};
static_assert(sizeof(Statement) == 128);

// Only a bound plan returned directly by our Binder::Bind is executable.
// Keep a snapshot so subsequent changes to the parsed statement cannot
// change what was bound. The logical extension node has no SQL children.
struct Rebound {
    using Binding = std::pair<uint64_t, uint64_t>;
    virtual ~Rebound() = default;
    virtual std::string sql(void *, void *) { unsupported(); }
    virtual std::vector<Binding> bindings() { return {{0, 0}}; }
    virtual uint64_t root_index() { return 0; }
    virtual std::string name() const { return "CUSTOM_OP"; }
    virtual std::string parameters() const { unsupported(); }
    virtual std::string render(void *, void *) const { return name(); }
    virtual void verify(void *) {
        if (kind != 255 || !children.empty() || !expressions.empty() ||
            types.size() != 1 || !(types.front() == make_type(Module{}, IB_BIGINT))) unsupported();
    }
    virtual uint64_t estimate(void *) { return 1; }
    virtual void serialize(void *) const { unsupported(); }
    virtual Node clone(void *) const { unsupported(); }
    virtual bool require_optimizer() const { return false; }
    virtual bool serializable() const { return false; }
    virtual bool has_projection_map() const { return false; }
    virtual std::vector<uint64_t> table_indexes() const { return {0}; }
    virtual void resolve() { types = {make_type(Module{}, IB_BIGINT)}; }

    // LogicalExtensionOperator adds four slots after LogicalOperator.
    virtual void *create_plan(void *, void *) { unsupported(); }
    virtual const std::string *verification_id() const noexcept { return nullptr; }
    virtual void resolve_bindings(void *, std::vector<Binding> &) { unsupported(); }
    virtual std::string extension_name() const { return format; }

    uint8_t kind = 255;
    std::vector<Node> children, expressions;
    Types types;
    uint64_t cardinality = 1;
    bool estimated = true;
    std::string format;
    Options options;
};
struct Bound {
    Node plan;
    Types types;
    Columns names;
    uint8_t set_operation = 0;
    std::vector<std::shared_ptr<void>> binders;
    std::vector<Bound> children;
    std::vector<Node> originals;
};
static_assert(sizeof(Bound) == 136);

struct BindScope {
    void *binder;
    const std::string &path;
    Rebound *result = nullptr;
    static thread_local BindScope *active;
    explicit BindScope(void *binder, const std::string &path) : binder(binder), path(path) {
        if (active) unsupported();
        active = this;
    }
    ~BindScope() { active = nullptr; }
};
thread_local BindScope *BindScope::active = nullptr;

// Public Binder::Bind(SQLStatement &), shared by both patch versions.
__attribute__((visibility("default"))) Bound bind_copy(void *, Statement &)
    asm("_ZN6duckdb6Binder4BindERNS_12SQLStatementE");
Bound bind_copy(void *binder, Statement &stmt) {
    auto *scope = BindScope::active;
    if (!scope || binder != scope->binder || scope->result || stmt.kind != 10) unsupported();
    stmt.validate();
    if (stmt.info->path != scope->path) unsupported();
    auto result = std::make_unique<Rebound>();
    result->format = stmt.info->format;
    result->options = stmt.info->options;
    result->resolve();
    Bound bound;
    bound.names = {"Count"};
    bound.types = result->types;
    scope->result = result.get();
    bound.plan.reset(result.release());
    return bound;
}

namespace {
// Packages are opened RTLD_NOW | RTLD_DEEPBIND. A hidden local binder
// cannot consume our query node. Require a resolved import of the worker
// method from the same DSO as the callback before passing it a statement.
bool imports_bind(Module &m, const Format &format) {
    if (!m.libraries) return true; // In-process registrations
    Dl_info info{};
    link_map *map = nullptr;
    if (!dladdr1(format.plan, &info, reinterpret_cast<void **>(&map), RTLD_DL_LINKMAP) || !map) return false;
    const ElfW(Rela) *plt = nullptr, *rela = nullptr;
    size_t plt_bytes = 0, rela_bytes = 0;
    for (auto *d = map->l_ld; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
        case DT_JMPREL: plt = reinterpret_cast<const ElfW(Rela) *>(d->d_un.d_ptr); break;
        case DT_PLTRELSZ: plt_bytes = d->d_un.d_val; break;
        case DT_RELA: rela = reinterpret_cast<const ElfW(Rela) *>(d->d_un.d_ptr); break;
        case DT_RELASZ: rela_bytes = d->d_un.d_val; break;
        }
    }
    auto bound = [&](const ElfW(Rela) *slots, size_t bytes, uint32_t kind) {
        if (!slots) return false;
        for (size_t i = 0; i < bytes / sizeof(*slots); ++i) {
            if (ELF64_R_TYPE(slots[i].r_info) != kind) continue;
            auto slot = reinterpret_cast<void *>(map->l_addr + slots[i].r_offset);
            if (at<decltype(&bind_copy)>(slot) == bind_copy) return true;
        }
        return false;
    };
    return bound(plt, plt_bytes, R_AARCH64_JUMP_SLOT) || bound(rela, rela_bytes, R_AARCH64_GLOB_DAT);
}

void bind_plan(void *client, const Format &source, Info &info) {
    auto binder = make_operator_binder(client);
    BindScope scope(binder.get(), info.path);
    Statement stmt(info);
    auto bound = reinterpret_cast<Bound (*)(void *, Statement &)>(source.plan)(binder.get(), stmt);
    check_operator_binder(binder.get());
    auto *plan = scope.result;
    if (!plan || bound.plan.get() != plan || bound.names != Columns{"Count"} || bound.types != plan->types ||
        bound.set_operation || !bound.binders.empty() || !bound.children.empty() || !bound.originals.empty())
        unsupported();
    plan->verify(client);
    info.format = std::move(plan->format);
    info.options = std::move(plan->options);
}

// Native clients that open the cursor directly can still resolve a writer
// in this module. SQL sessions use the hook below to reach other modules
// and Iceblood's built-in formats without running the planner twice.
const Format &rebind(Module &m, void *client, const Format &source, Info &info) {
    bind_plan(client, source, info);
    for (auto &fn : m.functions) {
        if (fn->desc.kind != IB_COPY || type_key(fn->name) != type_key(info.format)) continue;
        if (fn->data) unsupported(); // A local rewrite cannot select a provider.
        auto &writer = at<Format>(fn->definition.get(), callbacks);
        if (writer.plan || writer.write_error()) unsupported();
        info.format = fn->name;
        validate_options(info, writer, client);
        return writer;
    }
    unsupported();
}

// Only the format and bound scalar options can cross this hook. A planner
// cannot supply SQL, a replacement source, or a different path. Numeric
// options retain exact integer and decimal values on the way to the planner.
bool identifier(std::string_view text) {
    return !text.empty() && text.size() <= 4095 && !(text.front() >= '0' && text.front() <= '9') &&
           text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == text.npos;
}

Value number(Module &m, std::string_view text) {
    if (text.find_first_of("Ee") != text.npos) {
        double value;
        auto end = text.data() + text.size();
        auto result = std::from_chars(text.data(), end, value);
        if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(value)) unsupported();
        Value out{make_type(m, IB_DOUBLE), false};
        std::memcpy(&out.data, &value, sizeof(value));
        return out;
    }
    bool negative = !text.empty() && text.front() == '-';
    if (negative) text.remove_prefix(1);
    unsigned __int128 magnitude = 0;
    bool decimal = false;
    unsigned digits = 0, scale = 0;
    for (auto c : text) {
        if (!decimal && c == '.') {
            decimal = true;
            continue;
        }
        if (c < '0' || c > '9' || ++digits > 38) unsupported();
        magnitude = 10 * magnitude + unsigned(c - '0');
        if (decimal) ++scale;
    }
    if (!digits) unsupported();
    auto type = decimal ? IB_DECIMAL(digits, scale)
              : magnitude <= uint64_t(INT32_MAX) + negative ? IB_INTEGER
              : magnitude <= uint64_t(INT64_MAX) + negative ? IB_BIGINT : IB_HUGEINT;
    if (negative) magnitude = -magnitude;
    return Value{make_type(m, type), false, {uint64_t(magnitude), uint64_t(magnitude >> 64)}};
}

Value decode(Module &m, char tag, std::string_view text) {
    if (tag == 'n') return number(m, text);
    if (tag == 'b') {
        if (text != "true" && text != "false") unsupported();
        return Value{make_type(m, IB_BOOL), false, {uint64_t(text == "true"), 0}};
    }
    if (tag != 's' || text.size() % 2) unsupported();
    std::string bytes(text.size() / 2, '\0');
    for (auto &c : bytes) {
        unsigned char x;
        auto result = std::from_chars(text.data(), text.data() + 2, x, 16);
        if (result.ec != std::errc() || result.ptr != text.data() + 2) unsupported();
        c = char(x);
        text.remove_prefix(2);
    }
    Value value{make_type(m, IB_VARCHAR)};
    value.set_bytes(std::move(bytes));
    return value;
}

Options decode_options(Module &m, std::string_view payload) {
    Options result;
    while (!payload.empty()) {
        if (payload.front() != '\n' || result.size() >= 4096) unsupported();
        payload.remove_prefix(1);
        auto line = payload.substr(0, payload.find('\n'));
        payload.remove_prefix(line.size());
        auto sep = line.find(':');
        if (sep == line.npos || sep + 3 > line.size() || line[sep + 2] != ':') unsupported();
        auto name = type_key(std::string(line.substr(0, sep)));
        if (!identifier(name) || name == "format") unsupported();
        auto value = decode(m, line[sep + 1], line.substr(sep + 3));
        if (!result.emplace(name, std::vector<Value>{std::move(value)}).second) unsupported();
    }
    return result;
}

std::string encode_plan(const Info &info) {
    if (!identifier(info.format) || info.options.size() > 4096) unsupported();
    std::string payload = type_key(info.format);
    Columns keys;
    for (auto &entry : info.options) keys.push_back(type_key(entry.first));
    std::sort(keys.begin(), keys.end());
    for (auto &name : keys) {
        auto &values = info.options.at(name);
        if (!identifier(name) || name == "format" || values.size() != 1 || values[0].is_null) unsupported();
        auto &value = values[0];
        payload += '\n' + name;
        switch (value.type.id()) {
        case 25: {
            constexpr char hex[] = "0123456789abcdef";
            payload += ":s:";
            if (value.bytes().size() > (32u << 20)) unsupported();
            for (unsigned char c : value.bytes()) {
                payload += hex[c >> 4];
                payload += hex[c & 15];
            }
            break;
        }
        case 10: payload += ":b:" + render_scalar(value); break;
        case 11: case 12: case 13: case 14: case 21: case 22: case 23:
        case 28: case 29: case 30: case 31: case 49: case 50:
            payload += ":n:" + render_scalar(value);
            break;
        default: unsupported();
        }
        if (payload.size() > (64u << 20)) unsupported();
    }
    return payload;
}

// A document formatter can expose a separate row writer even when its
// plan calls a statically linked binder. Require the complete registration
// pattern and the same package for all three callbacks. Never substitute
// a formatter from a dependency or select among ambiguous overloads.
struct Documents {
    Function &formatter;
    const Format &writer;
};

bool same_package(void *left, void *right) {
    Dl_info a{}, b{};
    return dladdr(left, &a) && dladdr(right, &b) && a.dli_fbase == b.dli_fbase;
}

Documents documents(Module &m, void *client, const std::string &key, const Format &source) {
    auto *writer = lookup(m, key + "_rows");
    if (source.bind || source.read || source.options || source.select || source.sink || source.extension != key ||
        !writer || writer->plan || writer->write_error() || writer->select || !writer->ordinary() ||
        !writer->options || writer->extension != key || !same_package(source.plan, reinterpret_cast<void *>(writer->bind)))
        unsupported();
    Function *formatter = nullptr;
    for (auto &fn : m.functions) {
        if (fn->desc.kind != IB_SCALAR || type_key(fn->name) != "copy_format_" + key) continue;
        // Some variadic declarations end with an optional **kwargs slot.
        // No keyword struct is supplied to the formatter in this projection.
        bool kwargs = fn->args.size() == 3;
        auto mask = kwargs ? uint64_t{4} : 0;
        if (formatter || !fn->definition || !fn->desc.scalar || !(fn->desc.flags & IB_PARAMETERS) ||
            !(fn->desc.flags & IB_VARIADIC) || (fn->desc.flags & IB_EXPRESSION_NAMES) ||
            fn->table.base.positional != 2 || fn->table.base.optional != mask || fn->table.options != mask ||
            fn->desc.result != IB_VARCHAR || fn->args.size() != (kwargs ? 3u : 2u) ||
            fn->declared.size() != fn->args.size() || fn->names.size() != fn->args.size() ||
            (kwargs && (!fn->names.back() || std::strcmp(fn->names.back(), "**kwargs")))) unsupported();
        for (size_t i = 0; i < fn->args.size(); ++i)
            if (fn->args[i] != IB_ANY || !is_any(copy_type(fn->declared[i]))) unsupported();
        // std::function's manager belongs to the defining DSO.
        auto manager = at<void *>(fn->definition.get(), layout::properties + 8 + 16);
        if (!same_package(source.plan, manager)) unsupported();
        formatter = fn.get();
    }
    if (!formatter) unsupported();
    Names<Option> declared;
    OptionsInput input{declared};
    writer->options(client, input);
    auto accepts = [&](const char *name, uint64_t tag) {
        auto option = declared.find(name);
        return option != declared.end() && option->second.mode == 0 && option->second.type == make_type(m, tag);
    };
    if (declared.size() != 3 || !accepts("compression", IB_VARCHAR) ||
        !accepts("separated", IB_BOOL) || !accepts("explicit_start", IB_BOOL)) unsupported();
    return {*formatter, *writer};
}

struct Frame {
    ib_call_with_types frame{};
    ib_call &call = frame.base;
    ~Frame() { if (call.release) call.release(call.owner); }
};

struct Rows {
    Function &formatter;
    Module schema;
    Types types;
    Columns arguments;
    uint64_t tag;

    Rows(Function &formatter, const Columns &names, const Types &input, Columns arguments)
        : formatter(formatter), types(input), arguments(std::move(arguments)) {
        // The extra STRUCT and any nested children belong only to this COPY.
        schema.shapes = formatter.module->shapes;
        schema.fields = formatter.module->fields;
        Names<bool> seen;
        std::vector<std::pair<std::string, uint64_t>> fields;
        for (size_t i = 0; i < names.size(); ++i) {
            if (!seen.emplace(names[i], true).second)
                throw std::runtime_error("duplicate C++ COPY TO document field " + names[i]);
            fields.emplace_back(names[i], read_type(schema, &types.at(i)));
        }
        tag = schema.shape(IB_STRUCT, fields);
    }

    std::unique_ptr<Chunk> format(ib_call &input) const {
        auto n = input.count;
        if (n > 2048 || input.argc != types.size()) unsupported();
        if (!n) return std::make_unique<Chunk>(schema, std::vector<uint64_t>{IB_VARCHAR}, 0);
        // Encode through the regular STRUCT codec so nulls, wide values and
        // nested fields retain their native types in the scalar invocation.
        auto record = make_type(schema, tag);
        std::vector<ib_string> packed(n), output(n), literals;
        std::vector<uint8_t> valid(n), out_valid(n);
        std::vector<ib_vector> args{{tag, packed.data(), valid.data()}};
        Frame records;
        records.call.count = n;
        records.call.out = args.data();
        {
            Chunk rows(schema, std::vector<uint64_t>{tag}, n);
            for (size_t row = 0; row < n; ++row) {
                Value value{record};
                std::vector<Value> children;
                children.reserve(types.size());
                for (size_t i = 0; i < types.size(); ++i)
                    children.push_back(make_value(types[i], input.args[i], row));
                value.set_children(std::move(children));
                set_vector_value(rows.vector(), row, value);
            }
            rows.copy(records.call, n);
        }
        literals.reserve(arguments.size());
        for (auto &arg : arguments) {
            literals.push_back({arg.data(), arg.size()});
            args.push_back({IB_VARCHAR, &literals.back(), valid.data()});
        }
        Frame scalar;
        auto base = formatter.module->shapes.size();
        scalar.frame.type_count = schema.shapes.size() - base;
        scalar.frame.types = schema.shapes.data() + base;
        scalar.frame.present = (uint64_t{1} << args.size()) - 1;
        auto constants = scalar.frame.present - 1;
        if (formatter.table.options) args.push_back({}); // absent **kwargs, outside both masks
        ib_vector result{IB_VARCHAR, output.data(), out_valid.data()};
        auto &call = scalar.call;
        char error[IB_ERROR_SIZE]{};
        call.user = &formatter;
        call.error = error;
        call.other = &constants;
        call.args = args.data();
        call.argc = args.size();
        call.count = n;
        call.out = &result;
        if (!formatter.desc.scalar(&call)) throw std::runtime_error(error);
        if (call.count != n || std::find(out_valid.begin(), out_valid.end(), 0) != out_valid.end())
            throw std::runtime_error("invalid C++ COPY TO formatted row");
        return std::make_unique<Chunk>(schema, &result, 1, n);
    }
};

std::string option_text(const std::string &key, const Value &value) {
    if (value.type.id() != 25) throw std::runtime_error("expected text for COPY option " + key);
    return type_key(value.bytes());
}

bool option_bool(const std::string &key, const Value &value) {
    if (value.type.id() == 10) return value.data.lo != 0;
    if (value.type.id() == 25) {
        auto s = option_text(key, value);
        if (s == "true" || s == "1") return true;
        if (s == "false" || s == "0") return false;
    }
    throw std::runtime_error("expected boolean for COPY option " + key);
}

// A private planner cannot consume the worker's query node. Recognize
// specific registration contracts only in the package that owns the plan.
// All row conversion, option binding and output still use its callbacks.
bool owner(Module &m, const Format &source, const std::string &name) {
    if (!m.libraries) return m.name == name;
    Dl_info d{};
    if (!dladdr(source.plan, &d) || !d.dli_fname) return false;
    return std::filesystem::path(d.dli_fname).filename() == name + ".duckdb_extension";
}

const Format *companion(Module &m, const Format &source, const std::string &name) {
    auto writer = lookup(m, name);
    if (!writer || writer->plan || writer->writer_error() ||
        !same_package(source.plan, reinterpret_cast<void *>(writer->bind))) return nullptr;
    return writer;
}

const Format *paired_writer(Module &m, const Format &source, const std::string &key) {
    if (source.bind || source.sink || source.read || source.select || !owner(m, source, "miint")) return nullptr;
    if (key != "fasta" && key != "fastq" && key != "sam" && key != "bam") return nullptr;
    return companion(m, source, "_miint_" + key);
}

bool gff_writer(Module &m, const Format &source, const std::string &key) {
    return key == "gff" && source.plan && !source.bind && !source.sink && !source.select && !source.read &&
           owner(m, source, "miint") && companion(m, source, "_miint_fasta");
}

constexpr std::string_view orientation = "{ORIENTATION}";

std::string oriented(std::string path, const char *which) {
    auto i = path.find(orientation);
    if (i == path.npos || path.find('/', i) != path.npos || path.find(orientation, i + 1) != path.npos)
        throw std::runtime_error("split COPY needs exactly one {ORIENTATION} in the filename");
    return path.replace(i, orientation.size(), which);
}

bool dataset(Module &m, const Format &source, const std::string &key) {
    if (source.writer_error() || source.select || !same_package(source.plan, reinterpret_cast<void *>(source.bind)))
        return false;
    if (key == "lance") return owner(m, source, "lance_conversion");
    return (key == "duckport_lance" || key == "duckport_parquet") && owner(m, source, "duckport");
}

// Ion's text planner packs each input record as a STRUCT and applies
// to_ion. The binary writer accepts the original columns directly.
Documents ion(Module &m, const Format &source) {
    auto writer = companion(m, source, "ion_binary");
    if (!writer || !owner(m, source, "ion")) unsupported();
    Function *scalar = nullptr;
    for (auto &fn : m.functions) {
        if (fn->desc.kind != IB_SCALAR || type_key(fn->name) != "to_ion") continue;
        if (scalar || !fn->definition || !fn->desc.scalar || fn->desc.result != IB_VARCHAR ||
            (fn->desc.flags & (IB_EXPRESSION_NAMES | IB_VARIADIC | IB_RESOLVE_SCALAR)) ||
            fn->args.empty() || fn->args[0] != IB_ANY || fn->args.size() > 2 ||
            (fn->args.size() == 2 && (fn->table.options != 2 || fn->table.base.optional != 2)) ||
            !same_package(source.plan, at<void *>(fn->definition.get(), layout::properties + 8 + 16)))
            unsupported();
        scalar = fn.get();
    }
    if (!scalar) unsupported();
    return {*scalar, *writer};
}

struct IonText final : Stream {
    Rows rows;
    std::ofstream file;
    bool array, first = true;

    IonText(Function &formatter, const Columns &names, const Types &types, const std::string &path, bool array)
        : rows(formatter, names, types, {}), array(array) {
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(path, std::ios::binary);
        if (array) file << "[\n";
    }
    void write(ib_call &call) override {
        auto lines = rows.format(call);
        for (size_t i = 0; i < call.count; ++i) {
            if (array && !first) file << ",\n";
            file << chunk_value(lines->chunk(), 0, i).bytes();
            if (!array) file << '\n';
            first = false;
        }
    }
    void finish() override {
        if (array) file << "\n]\n";
        file.close();
    }
};

const Format &ion_plan(Module &m, void *client, const Format &source, Info &info,
                       const Columns &names, const Types &types, Plan &plan) {
    auto pair = ion(m, source);
    bool binary = false, array = false;
    for (auto &[name, values] : info.options) {
        auto key = type_key(name);
        if (key == "binary") binary = option_bool(name, values.at(0));
        else if (key == "array") array = option_bool(name, values.at(0));
        else throw std::runtime_error("unsupported COPY TO Ion option " + name);
    }
    info.options.erase("binary");
    if (binary) {
        info.format = "ion_binary";
        validate_options(info, pair.writer, client);
    } else plan.stream = std::make_unique<IonText>(pair.formatter, names, types, info.path, array);
    return pair.writer;
}

const Format *gord_writer(Module &m, const Format &source, const std::string &key) {
    if (key != "gord" || !owner(m, source, "gorz")) return nullptr;
    auto writer = companion(m, source, "gorz");
    if (!writer || writer->select || writer->prepare || writer->init_operator || !writer->ordinary()) return nullptr;
    return writer;
}

// A GORD folder consists of an ordered set of GORZ files and a range
// dictionary. The host sorts the input by its first two columns. Open one
// writer at a time, retaining its local state even across batch boundaries.
// Never use the unsanitized partition key as a path component.
struct Dictionary final : Stream {
    Module &module;
    Context &context;
    const Format &writer;
    const Columns &names;
    const Types &types;
    std::string root;
    std::ofstream index;
    uint64_t split = 0, files = 0, bin = 0, first = 0, last = 0;
    std::string chrom, filename;
    Info part;
    Owned bound, global, local;

    static bool field(const std::string &s) {
        return !s.empty() && s.find_first_of("\r\n\t,\0", 0, 5) == s.npos;
    }

    Dictionary(Module &m, Context &context, const Format &writer, const Info &info,
               const Columns &names, const Types &types)
        : module(m), context(context), writer(writer), names(names), types(types), root(info.path) {
        if (types.size() < 2 || types[0].id() != 25 ||
            !((types[1].id() >= 11 && types[1].id() <= 14) || (types[1].id() >= 28 && types[1].id() <= 31)))
            throw std::runtime_error("COPY TO GORD requires a text column followed by an integer column");
        for (auto &[name, values] : info.options) {
            if (type_key(name) != "split") throw std::runtime_error("unsupported COPY TO GORD option " + name);
            auto text = render_scalar(values.at(0));
            if (type_key(text) == "chrom") continue;
            auto end = text.data() + text.size();
            auto parsed = std::from_chars(text.data(), end, split);
            if (parsed.ec != std::errc{} || parsed.ptr != end || !split || split > INT64_MAX)
                throw std::runtime_error("COPY TO GORD requires SPLIT 'chrom' or a positive integer");
            // Up to 1000 means a target number of files over 3 billion
            // positions. Larger values are the partition width itself.
            if (split <= 1000) split = 3000000000ULL / split;
        }
        if (!std::filesystem::create_directory(root)) unsupported();
        index.exceptions(std::ios::badbit | std::ios::failbit);
        index.open(root + "/thedict.gord", std::ios::binary);
        index << "## SERIAL = 0\n## LINE_FILTER = false\n## COLUMNS = ";
        for (size_t i = 0; i < names.size(); ++i) {
            if (!field(names[i])) throw std::runtime_error("invalid GORD column name");
            if (i) index << ',';
            index << names[i];
        }
        index << "\n#File\tSource\tChrStart\tPosStart\tChrStop\tPosStop\tTags\n";
        part.format = "gorz";
        part.options["meta"] = {Value{make_type(m, IB_BOOL), false, {1, 0}}};
        validate_options(part, writer, context.client());
    }

    void open(const std::string &name, uint64_t pos, uint64_t group) {
        if (++files > 65535) throw std::runtime_error("too many COPY TO GORD partitions");
        chrom = name;
        bin = group;
        first = pos;
        filename = chrom;
        for (auto &c : filename)
            if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') && c != '-' && c != '.')
                c = '_';
        if (split) filename += "_" + std::to_string(bin * split) + "_" + std::to_string((bin + 1) * split - 1);
        filename += ".gorz";
        part.path = root + "/" + filename;
        if (std::filesystem::exists(std::filesystem::symlink_status(part.path)))
            throw std::runtime_error("duplicate COPY TO GORD partition filename");
        WriteInput input{part, writer.data, writer.extension};
        bound = writer.bind(context.client(), input, names, types);
        if (!bound) throw std::runtime_error("null GORZ bind data");
        global = writer.global(context.client(), bound.get(), part.path);
        if (!global) throw std::runtime_error("null GORZ global state");
        local = writer.local(context.execution(), bound.get());
        if (!local) throw std::runtime_error("null GORZ local state");
    }

    void close() {
        if (!bound) return;
        writer.combine(context.execution(), bound.get(), global.get(), local.get());
        local.reset();
        writer.finalize(context.client(), bound.get(), global.get());
        global.reset();
        bound.reset();
        if (!std::filesystem::is_regular_file(part.path) || !std::filesystem::is_regular_file(part.path + ".meta"))
            throw std::runtime_error("incomplete COPY TO GORD partition");
        index << filename << '\t' << files << '\t' << chrom << '\t' << first << '\t' << chrom << '\t' << last << "\t\n";
    }

    void write(ib_call &call) override {
        auto sink = [&](size_t start, size_t end) {
            if (start == end) return;
            Chunk rows(module, call.args, types.size(), end - start, start, 0, &types);
            writer.sink(context.execution(), bound.get(), global.get(), local.get(), rows.chunk());
        };
        size_t start = 0;
        for (size_t i = 0; i < call.count; ++i) {
            auto key = make_value(types[0], call.args[0], i);
            auto position = make_value(types[1], call.args[1], i);
            if (key.is_null || !field(key.bytes()) || position.is_null)
                throw std::runtime_error("invalid COPY TO GORD partition key");
            auto &name = key.bytes();
            auto pos = call.args[1].data ? at<uint64_t>(call.args[1].data, i * 8) : UINT64_MAX;
            if (pos > INT64_MAX) throw std::runtime_error("invalid COPY TO GORD position");
            if (bound && (name < chrom || (name == chrom && pos < last)))
                throw std::runtime_error("COPY TO GORD needs input ordered by columns 1 and 2");
            auto group = split ? pos / split : 0;
            if (!bound || name != chrom || group != bin) {
                sink(start, i);
                close();
                open(name, pos, group);
                start = i;
            }
            last = pos;
        }
        sink(start, call.count);
    }

    void finish() override {
        close();
        index.close();
    }
};

const Format &document_plan(Module &m, void *client, const Format &source, Info &info,
                            Columns &names, Types &types, Projection &transform) {
    auto key = type_key(info.format);
    auto pair = documents(m, client, key, source);
    std::string style = "block", layout = "document", multiline = "auto", indent = "2";
    bool start = false;
    std::optional<bool> separator;
    Options options;
    for (auto &[name, values] : info.options) {
        if (values.size() != 1 || values.front().is_null) unsupported();
        const auto &value = values.front();
        auto option = type_key(name);
        if (option == "style") style = option_text(name, value);
        else if (option == "layout") layout = option_text(name, value);
        else if (option == "multiline") multiline = option_text(name, value);
        else if (option == "indent") {
            if (value.type.id() == 25) indent = value.bytes();
            else if (value.type.id() == 13 || value.type.id() == 14) indent = std::to_string(value.data.lo);
            else throw std::runtime_error("invalid COPY indent");
        } else if (option == "explicit_start") start = option_bool(name, value);
        else if (option == "document_separator") separator = option_bool(name, value);
        else if (option == "compression" && value.type.id() == 25) options.emplace(option, values);
        else throw std::runtime_error("unsupported COPY TO document option " + name);
    }
    if (style != "block" && style != "flow") throw std::runtime_error("invalid COPY style");
    if (layout != "document" && layout != "sequence") throw std::runtime_error("invalid COPY layout");
    if (multiline != "auto" && multiline != "literal" && multiline != "quoted")
        throw std::runtime_error("invalid COPY multiline");
    int width = 0;
    auto parsed = std::from_chars(indent.data(), indent.data() + indent.size(), width);
    if (parsed.ec != std::errc{} || parsed.ptr != indent.data() + indent.size() || width < 1 || width > 10)
        throw std::runtime_error("invalid COPY indent");
    bool sequence = layout == "sequence";
    if ((sequence && separator == true) || (!sequence && style == "block" && separator == false))
        throw std::runtime_error("incompatible COPY document separator");
    bool separated = !sequence && separator.value_or(style == "block");
    if (start && !separated) throw std::runtime_error("COPY explicit_start requires document separators");
    auto flag = [&](bool set) { return Value{make_type(m, IB_BOOL), false, {uint64_t(set), 0}}; };
    options.emplace("separated", std::vector<Value>{flag(separated)});
    options.emplace("explicit_start", std::vector<Value>{flag(start)});
    Columns args;
    if (info.options.count("style")) args.push_back(style);
    args.insert(args.end(), {"document", layout, style, multiline, indent});
    auto rows = std::make_shared<Rows>(pair.formatter, names, types, std::move(args));
    transform = [rows](ib_call &call) { return rows->format(call); };
    names = {pair.formatter.name};
    types = {make_type(m, IB_VARCHAR)};
    info.format = key + "_rows";
    info.options = std::move(options);
    return pair.writer;
}
}

// MIINT opens the second file lazily. Require exactly R1 and optionally
// R2, both private regular files. Link without replacement so neither a
// collision nor a late symlink can overwrite an unrelated destination.
// Keep the staging links until both succeed to identify our own first
// file during rollback. StagedFile removes those links on cursor close.
void publish_split(const std::string &staged, const std::string &destination) {
    namespace fs = std::filesystem;
    fs::path first = oriented(staged, "R1"), second = oriented(staged, "R2");
    fs::path one = oriented(destination, "R1"), two = oriented(destination, "R2");
    bool have_first = false, have_second = false;
    for (auto &entry : fs::directory_iterator(first.parent_path())) {
        if (!fs::is_regular_file(entry.symlink_status()) || entry.hard_link_count() != 1)
            throw std::runtime_error("split COPY did not produce a private regular file");
        if (entry.path() == first) have_first = true;
        else if (entry.path() == second) have_second = true;
        else throw std::runtime_error("unexpected split COPY output");
    }
    if (!have_first) throw std::runtime_error("missing split COPY R1 output");
    for (auto &path : {one, two})
        if (fs::exists(fs::symlink_status(path))) throw std::runtime_error("split COPY destination already exists");
    fs::create_hard_link(first, one);
    if (!have_second) return;
    try {
        fs::create_hard_link(second, two);
    } catch (...) {
        if (fs::is_regular_file(fs::symlink_status(one)) && fs::equivalent(first, one)) fs::remove(one);
        throw;
    }
}

void publish_rewrites(Module &m) {
    Names<const Format *> planners;
    for (auto &fn : m.functions) {
        if (fn->desc.kind != IB_COPY) continue;
        if (fn->data) continue; // Provider writer already rebound by the adapter.
        auto &format = at<Format>(fn->definition.get(), callbacks);
        auto key = type_key(fn->name);
        if (format.plan && (imports_bind(m, format) || gord_writer(m, format, key) || lake_writer(m, format, key) ||
                            gff_writer(m, format, key) || paired_writer(m, format, key)))
            planners.emplace(fn->name, &format);
    }
    if (planners.empty()) return;
    add_hook(m, "copy", [&m, planners = std::move(planners)](const std::string &name, const std::string &path,
                                                            const std::string &payload) -> std::optional<std::string> {
        auto it = planners.find(name);
        if (it == planners.end()) return {};
        auto key = type_key(name);
        if (lake_writer(m, *it->second, key))
            return bind_lake(m, *it->second, name, path, decode_options(m, payload));
        check_destination(path);
        if (!imports_bind(m, *it->second)) {
            if (gff_writer(m, *it->second, key)) return "@header";
            if (paired_writer(m, *it->second, key)) {
                if ((key != "fasta" && key != "fastq") || path.find(orientation) == path.npos) return {};
                for (auto which : {"R1", "R2"}) check_destination(oriented(path, which));
                return "@orientation";
            }
            return "@order12";
        }
        Context context(m, Context::Role::bind);
        Info info;
        info.format = it->first;
        info.path = path;
        info.options = decode_options(m, payload);
        validate_options(info, *it->second, context.client());
        bind_plan(context.client(), *it->second, info);
        return encode_plan(info);
    });
}

const char *rewrite_error(Module &m, const std::string &name) {
    auto *source = lookup(m, name);
    if (!source || !source->plan) return "missing C++ COPY TO plan callback";
    if (imports_bind(m, *source)) return nullptr;
    auto key = type_key(name);
    if (lake_writer(m, *source, key) || gff_writer(m, *source, key)) return nullptr;
    if (dataset(m, *source, key) || paired_writer(m, *source, key) || gord_writer(m, *source, key)) return nullptr;
    try {
        if (key == "ion") {
            ion(m, *source);
            return nullptr;
        }
        Context context(m, Context::Role::bind);
        documents(m, context.client(), key, *source);
        return nullptr;
    } catch (const std::exception &) {
        return "C++ COPY TO requires a private plan rewrite";
    }
}

const Format &rewrite(Module &m, Context &context, const Format &source, Info &info,
                      Columns &names, Types &types, Projection &transform, Plan &plan) {
    auto client = context.client();
    if (imports_bind(m, source)) return rebind(m, client, source, info);
    auto key = type_key(info.format);
    if (gff_writer(m, source, key)) {
        plan.stream = std::make_unique<Gff>(info, names, types);
        return source;
    }
    if (auto writer = paired_writer(m, source, key)) {
        if ((key == "fasta" || key == "fastq") && info.path.find(orientation) != info.path.npos) {
            oriented(info.path, "R1");
            plan.split = true;
        }
        info.format = "_miint_" + key;
        validate_options(info, *writer, client);
        return *writer;
    }
    if (auto writer = gord_writer(m, source, key)) {
        plan.exclusive = true;
        plan.stream = std::make_unique<Dictionary>(m, context, *writer, info, names, types);
        return *writer;
    }
    if (dataset(m, source, key)) {
        // Sampling and generated columns require a new input projection.
        // Bind the complete stream only, never ignore planner options.
        if (!info.options.empty()) throw std::runtime_error("unsupported dataset COPY TO options");
        plan.exclusive = true;
        return source;
    }
    if (key == "ion") return ion_plan(m, client, source, info, names, types, plan);
    return document_plan(m, client, source, info, names, types, transform);
}
}
