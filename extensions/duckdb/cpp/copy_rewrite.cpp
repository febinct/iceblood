#include "copy_rewrite.hpp"
#include "aliases.hpp"
#include "context.hpp"
#include "planning.hpp"
#include "registration.hpp"
#include <charconv>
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

const Format &rebind(Module &m, void *client, const Format &source, Info &info) {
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
    for (auto &fn : m.functions) {
        if (fn->desc.kind != IB_COPY || type_key(fn->name) != type_key(plan->format)) continue;
        auto &writer = at<Format>(fn->definition.get(), callbacks);
        if (writer.plan || writer.write_error()) unsupported();
        info.format = fn->name;
        info.options = std::move(plan->options);
        validate_options(info, writer, client);
        return writer;
    }
    unsupported();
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

const char *rewrite_error(Module &m, const std::string &name) {
    auto *source = lookup(m, name);
    if (!source || !source->plan) return "missing C++ COPY TO plan callback";
    if (imports_bind(m, *source)) return nullptr;
    try {
        Context context(m, Context::Role::bind);
        documents(m, context.client(), type_key(name), *source);
        return nullptr;
    } catch (const std::exception &) {
        return "C++ COPY TO requires a private plan rewrite";
    }
}

const Format &rewrite(Module &m, void *client, const Format &source, Info &info,
                      Columns &names, Types &types, Projection &transform) {
    if (imports_bind(m, source)) return rebind(m, client, source, info);
    return document_plan(m, client, source, info, names, types, transform);
}
}
