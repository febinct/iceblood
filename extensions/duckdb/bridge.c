// The unstable DuckDB 2.0 C API, hosted by an ordinary Iceblood extension.
#include "bridge.h"
#include "arrow.h"
#include "callbacks.h"
#include "config.h"
#include "copy.h"
#include "files.h"
#include "packed.h"
#include "tables.h"
#include "types.h"
#include "vectors.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define OK DUCKDB_V2_ERROR_NONE
typedef duckdb_v2_function_signature_handle signature_handle;
typedef duckdb_v2_function_docs_handle docs_handle;
typedef duckdb_v2_extension_handle module_handle;
typedef struct _duckdb_extension_info module;

// Keep a stack of active callbacks per thread. Registration can itself invoke
// an aggregate's size callback. Unsupported setters must fail the load even
// when the extension ignores their return codes and passes NULL for err.
static _Thread_local error_handle active;

error_handle ib_duck_begin(ib_duck_error_slot *slot) {
    slot->handle.internal_ptr = slot;
    slot->previous = active;
    active = &slot->handle;
    return active;
}

static DUCKDB_V2_ERROR error_info_destroy(error_handle *err) {
    if (err && *err) {
        ib_duck_error_slot *slot = (*err)->internal_ptr;
        if (!slot->owned) return DUCKDB_V2_ERROR_API;
        free(slot->message);
        free(slot);
        *err = NULL;
    }
    return OK;
}

static DUCKDB_V2_ERROR error_info_get_code(error_handle err, DUCKDB_V2_ERROR *out) {
    if (!err || !out) return DUCKDB_V2_ERROR_INPUT_INVALID;
    ib_duck_error_slot *slot = err->internal_ptr;
    *out = slot->code;
    return OK;
}

static DUCKDB_V2_ERROR error_info_set_code(error_handle err, DUCKDB_V2_ERROR code) {
    if (err) {
        ib_duck_error_slot *slot = err->internal_ptr;
        slot->code = code;
    }
    return OK;
}

static DUCKDB_V2_ERROR error_info_get_text(error_handle err, duckdb_v2_str *out) {
    if (!err || !out) return DUCKDB_V2_ERROR_INPUT_INVALID;
    ib_duck_error_slot *slot = err->internal_ptr;
    *out = (duckdb_v2_str){slot->message, slot->length};
    return OK;
}

static DUCKDB_V2_ERROR error_info_get_raw_text(error_handle err, duckdb_v2_str *out) {
    if (!err || !out) return DUCKDB_V2_ERROR_INPUT_INVALID;
    ib_duck_error_slot *slot = err->internal_ptr;
    *out = (duckdb_v2_str){0};
    if (slot->raw_offset && slot->raw_offset < slot->length) {
        out->ptr = slot->message + slot->raw_offset;
        out->len = slot->length - slot->raw_offset;
    }
    return OK;
}

// Engine diagnostics carry a category and a raw body. A callback that sets
// custom text supplies the entire display string and clears the raw body.
static DUCKDB_V2_ERROR set_text(ib_duck_error_slot *slot, const char *prefix, const char *data, idx_t len) {
    size_t offset = strlen(prefix);
    if (len >= SIZE_MAX - offset) return DUCKDB_V2_ERROR_INPUT_OBJECT_SIZE;
    char *message = malloc(offset + len + 1);
    if (!message) return DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY;
    memcpy(message, prefix, offset);
    if (len) memcpy(message + offset, data, len);
    message[offset + len] = 0;
    free(slot->message);
    slot->message = message;
    slot->length = offset + len;
    slot->raw_offset = offset;
    return OK;
}

static DUCKDB_V2_ERROR error_info_set_text(error_handle err, const duckdb_v2_str *text) {
    if (!err) return OK;
    if (!text || (text->len && !text->ptr)) return DUCKDB_V2_ERROR_INPUT_INVALID;
    return set_text(err->internal_ptr, "", text->ptr, text->len);
}

static ib_duck_error_slot *ensure_slot(error_handle *err) {
    if (*err) return (*err)->internal_ptr;
    ib_duck_error_slot *slot = calloc(1, sizeof(*slot));
    if (!slot) return NULL;
    slot->owned = true;
    slot->handle.internal_ptr = slot;
    *err = &slot->handle;
    return slot;
}

DUCKDB_V2_ERROR ib_duck_fail(error_handle *err, DUCKDB_V2_ERROR code, const char *message) {
    if (!err) return code;
    ib_duck_error_slot *slot = ensure_slot(err);
    if (!slot) return DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY;
    if (!slot->code) {
        const char *prefix = "API Error: ";
        if (code == DUCKDB_V2_ERROR_INPUT_INVALID) prefix = "Invalid Input Error: ";
        if (code == DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY) prefix = "Out of Memory Error: ";
        if (code == DUCKDB_V2_ERROR_INPUT_OBJECT_SIZE) prefix = "Out of Range Error: ";
        DUCKDB_V2_ERROR status = set_text(slot, prefix, message, strlen(message));
        slot->code = status ? status : code;
        return slot->code;
    }
    return code;
}

DUCKDB_V2_ERROR ib_duck_error(error_handle *err, const char *message) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_API, message);
}

DUCKDB_V2_ERROR ib_duck_unsupported(error_handle *err, const char *message) {
    // A private error slot lets the extension handle the failure itself.
    if (!err && active) err = &active;
    return ib_duck_error(err, message);
}

#define unsupported ib_duck_unsupported
#include "unsupported.inc"

static DUCKDB_V2_ERROR transfer_error(error_handle *err, ib_duck_error_slot *source) {
    if (!source->code || !err) return source->code;
    ib_duck_error_slot *target = ensure_slot(err);
    if (!target) return DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY;
    if (!target->code) {
        free(target->message);
        target->message = source->message;
        target->length = source->length;
        target->raw_offset = source->raw_offset;
        target->code = source->code;
        source->message = NULL;
    }
    return source->code;
}

static ib_duck_error_slot *end_callback(error_handle *err) {
    ib_duck_error_slot *slot = active->internal_ptr;
    active = slot->previous;
    if (*err != &slot->handle) {
        if (*err) {
            error_handle target = &slot->handle;
            transfer_error(&target, (*err)->internal_ptr);
            error_info_destroy(err);
        } else {
            slot->code = DUCKDB_V2_ERROR_API;
        }
    }
    *err = NULL;
    return slot;
}

DUCKDB_V2_ERROR ib_duck_propagate(error_handle *err, error_handle *source) {
    ib_duck_error_slot *slot = end_callback(source);
    DUCKDB_V2_ERROR code = transfer_error(err, slot);
    free(slot->message);
    return code;
}

int32_t ib_duck_finish(ib_call *call, error_handle *err) {
    ib_duck_error_slot *slot = end_callback(err);
    if (slot->code && call && call->error) {
        // Only Iceblood's error buffer requires a bounded C string.
        if (slot->length) {
            size_t n = slot->length < IB_ERROR_SIZE ? slot->length : IB_ERROR_SIZE - 1;
            while (n && ((unsigned char)slot->message[n] & 0xc0) == 0x80) --n;
            for (size_t i = 0; i < n; ++i) call->error[i] = slot->message[i] ? slot->message[i] : '?';
            call->error[n] = 0;
        } else {
            snprintf(call->error, IB_ERROR_SIZE, "DuckDB extension error %d", (int)slot->code);
        }
    }
    free(slot->message);
    return !slot->code;
}

// The module keeps the callbacks alive after the extension destroys its
// builder handles. Freeze registered definitions, including borrowed signatures.
typedef struct definition {
    struct definition *next;
    ib_duck_function fn;
    uint64_t args[IB_MAX_DYNAMIC_ARGS];
    duckdb_v2_identifier_t parameters[IB_MAX_DYNAMIC_ARGS];
    ib_duck_table scan;
    struct _duckdb_v2_table_function table;
    struct _duckdb_v2_macro_function macro;
    struct _duckdb_v2_multi_file_function multi_file;
    char *single_file, *reader_type, *extension;
    char *body;
    bool table_macro;
    struct _duckdb_v2_scalar_function scalar;
    struct _duckdb_v2_aggregate_function aggregate;
    struct _duckdb_v2_function_signature signature;
    struct _duckdb_v2_function_docs docs;
    char *name;
    bool registered, borrowed, kwargs;
    logical *varargs;
    ib_duck_function *arities;
    const char *skipped;
} definition;

typedef struct custom_type {
    struct _duckdb_v2_custom_type handle;
    module *owner;
    char *name;
    logical *base;
} custom_type;

struct _duckdb_extension_info {
    ib_extension_with_types desc;
    ib_registry registry;
    void *library;
    char name[256], version[33];
    struct _duckdb_v2_context context;
    struct _duckdb_v2_factory factory;
    duckdb_ext_api_v2 api;
    ib_duck_config settings;
    ib_duck_copy *copies;
    struct _duckdb_v2_file_system file_system;
    const ib_host *host;
    bool requested, loading;
    definition *definitions;
    ib_function *functions;
    size_t alias_count;
    logical *aliases[1024];
};

ib_duck_copy **ib_duck_copy_list(module_handle m) {
    return m && m->loading ? &m->copies : NULL;
}

duckdb_v2_file_system_handle ib_duck_file_system(duckdb_v2_context_handle context) {
    module *m = context ? context->internal_ptr : NULL;
    return m ? &m->file_system : NULL;
}

ib_duck_config *ib_duck_settings(module_handle m) {
    return m ? &m->settings : NULL;
}

logical *ib_lookup_alias(factory_handle factory, const duckdb_v2_str *name) {
    module *m = factory->internal_ptr;
    for (size_t i = 0; i < m->alias_count; ++i) {
        logical *t = m->aliases[i];
        if (ib_duck_same_identifier(*name, (duckdb_v2_str){t->alias, strlen(t->alias)})) return ib_retain(t);
    }
    return NULL;
}

typedef duckdb_v2_custom_type_handle custom_handle;

static DUCKDB_V2_ERROR custom_type_create(factory_handle factory, custom_handle *out, error_handle *err) {
    if (!factory || !out) return ib_duck_error(err, "invalid custom type factory or result");
    custom_type *t = calloc(1, sizeof(*t));
    if (!t) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate custom type");
    t->handle.internal_ptr = t;
    t->owner = factory->internal_ptr;
    *out = &t->handle;
    return OK;
}

static DUCKDB_V2_ERROR custom_type_set_name(custom_handle h, const duckdb_v2_identifier_t *name, error_handle *err) {
    if (!h || !name || !name->len || name->len >= 4096 || !ib_duck_utf8(name->ptr, name->len) ||
        memchr(name->ptr, 0, name->len)) return ib_duck_error(err, "invalid custom type name");
    custom_type *t = h->internal_ptr;
    char *copy = malloc(name->len + 1);
    if (!copy) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate custom type name");
    memcpy(copy, name->ptr, name->len);
    copy[name->len] = 0;
    free(t->name);
    t->name = copy;
    return OK;
}

static DUCKDB_V2_ERROR custom_type_set_base_type(custom_handle h, type_handle base, error_handle *err) {
    if (!h || !base) return ib_duck_error(err, "invalid custom base type");
    custom_type *t = h->internal_ptr;
    logical *next = ib_retain(ib_logical(base));
    ib_release(t->base);
    t->base = next;
    return OK;
}

static DUCKDB_V2_ERROR custom_type_destroy(custom_handle *h) {
    if (h && *h) {
        custom_type *t = (*h)->internal_ptr;
        free(t->name);
        ib_release(t->base);
        free(t);
        *h = NULL;
    }
    return OK;
}

static DUCKDB_V2_ERROR extension_register_custom_type(module_handle m, custom_handle h, error_handle *err) {
    custom_type *t = h ? h->internal_ptr : NULL;
    if (!m || !m->loading || !t || t->owner != m || !t->name || !t->base || t->base->kind == IB_ANY)
        return ib_duck_error(err, "invalid custom type registration");
    duckdb_v2_str name = {t->name, strlen(t->name)};
    logical *previous = ib_lookup_alias(&m->factory, &name);
    if (previous) {
        ib_release(previous);
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "duplicate custom type name");
    }
    if (m->alias_count == 1024) return unsupported(err, "too many custom types");
    logical *alias = ib_alias(t->base, &name);
    if (!alias) return ib_duck_error(err, "cannot create custom type alias");
    m->aliases[m->alias_count++] = alias;
    return OK;
}

factory_handle ib_duck_context_factory(duckdb_v2_context_handle ctx) {
    module *m = ctx ? ctx->internal_ptr : NULL;
    return m ? &m->factory : NULL;
}

static DUCKDB_V2_ERROR context_get_factory(duckdb_v2_context_handle ctx, factory_handle *out, error_handle *err) {
    if (!out || !(*out = ib_duck_context_factory(ctx))) return ib_duck_error(err, "invalid context or factory output");
    return OK;
}

static DUCKDB_V2_ERROR library_version(duckdb_v2_str *out, error_handle *err) {
    if (!out) return ib_duck_error(err, "missing DuckDB version output");
    *out = (duckdb_v2_str){VERSION, sizeof(VERSION) - 1};
    return OK;
}

static definition *create(factory_handle factory, uint64_t kind, error_handle *err) {
    module *m = factory ? factory->internal_ptr : NULL;
    if (!m || !m->loading) {
        ib_duck_error(err, "DuckDB functions can only be created during registration");
        return NULL;
    }
    definition *d = calloc(1, sizeof(*d));
    if (!d) {
        ib_duck_error(err, "cannot allocate DuckDB function");
        return NULL;
    }
    d->next = m->definitions;
    m->definitions = d;
    d->fn.context = &m->context;
    d->fn.defaults = d->scan.defaults;
    d->fn.parameters = d->parameters;
    d->macro.internal_ptr = d;
    d->multi_file.internal_ptr = d;
    d->fn.desc.kind = kind;
    d->fn.desc.args = d->args;
    d->fn.desc.user = &d->fn;
    d->fn.registry = &m->registry;
    d->table.internal_ptr = d;
    d->scalar.internal_ptr = d;
    d->aggregate.internal_ptr = d;
    d->signature.internal_ptr = d;
    d->docs.internal_ptr = d;
    return d;
}

static void release_user(definition *d) {
    duckdb_v2_opaque data = d->fn.user;
    d->fn.user = (duckdb_v2_opaque){0};
    if (data.destroy) data.destroy(data.ptr);
}

static DUCKDB_V2_ERROR set_name(definition *d, const duckdb_v2_identifier_t *name, error_handle *err) {
    if (!name || !name->ptr || !name->len || name->len >= 4096 || memchr(name->ptr, 0, name->len))
        return ib_duck_error(err, "invalid DuckDB function name");
    char *copy = malloc(name->len + 1);
    if (!copy) return ib_duck_error(err, "cannot allocate DuckDB function name");
    memcpy(copy, name->ptr, name->len);
    copy[name->len] = 0;
    free(d->name);
    d->name = copy;
    d->fn.desc.name = copy;
    return OK;
}

static DUCKDB_V2_ERROR set_property(definition *d, DUCKDB_V2_FUNCTION_PROPERTY_KEY key,
                                    DUCKDB_V2_FUNCTION_PROPERTY_VALUE value, error_handle *err) {
    uint64_t *flags = &d->fn.desc.flags;
    switch (key) {
    case DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING:
        if (value == DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL) *flags |= IB_CALLED_ON_NULL;
        else if (value == DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_DEFAULT) *flags &= ~IB_CALLED_ON_NULL;
        else break;
        return OK;
    case DUCKDB_V2_FUNCTION_PROPERTY_STABILITY:
        if (value == DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE && d->fn.desc.kind == IB_SCALAR)
            *flags |= IB_VOLATILE;
        else if (value == DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT) *flags &= ~IB_VOLATILE;
        else break;
        return OK;
    case DUCKDB_V2_FUNCTION_PROPERTY_COLLATION_HANDLING:
        if (value == DUCKDB_V2_FUNCTION_PROPERTY_COLLATION_HANDLING_IGNORE) *flags |= IB_IGNORE_COLLATION;
        else if (value == DUCKDB_V2_FUNCTION_PROPERTY_COLLATION_HANDLING_PROPAGATE) *flags &= ~IB_IGNORE_COLLATION;
        else break;
        return OK;
    case DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY:
        // Iceblood always checks the return code, even for infallible functions.
        if (value == DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_INFALLIBLE ||
            value == DUCKDB_V2_FUNCTION_PROPERTY_FALLIBILITY_FALLIBLE) return OK;
        break;
    case DUCKDB_V2_FUNCTION_PROPERTY_AGG_ORDER_DEPENDENT:
        if (d->fn.desc.kind == IB_AGGREGATE &&
            (value == DUCKDB_V2_FUNCTION_PROPERTY_AGG_ORDER_DEPENDENT_YES ||
             value == DUCKDB_V2_FUNCTION_PROPERTY_AGG_ORDER_DEPENDENT_NO)) return OK;
        break;
    case DUCKDB_V2_FUNCTION_PROPERTY_AGG_DISTINCT_DEPENDENT:
        if (d->fn.desc.kind == IB_AGGREGATE &&
            (value == DUCKDB_V2_FUNCTION_PROPERTY_AGG_DISTINCT_DEPENDENT_YES ||
             value == DUCKDB_V2_FUNCTION_PROPERTY_AGG_DISTINCT_DEPENDENT_NO)) return OK;
        break;
    default:
        break;
    }
    return unsupported(err, "unsupported DuckDB function property");
}

static DUCKDB_V2_ERROR function_signature_add_parameter(signature_handle sig, const duckdb_v2_identifier_t *name,
                                                        type_handle type, duckdb_v2_value_handle value,
                                                        DUCKDB_V2_FUNCTION_PARAMETER_KIND kind, error_handle *err) {
    definition *d = sig ? sig->internal_ptr : NULL;
    if (!d || d->registered || !type) return ib_duck_error(err, "invalid DuckDB function parameter");
    bool table = d->fn.desc.kind == IB_TABLE;
    bool named = kind == DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY;
    bool positional = kind == DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY;
    if (!d->fn.desc.kind && (kind != DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD || !name || !name->len))
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "macros require standard parameters");
    if (kind == DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_VARIADIC ||
        kind == DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_VARIADIC) {
        if (value || !name || name->len >= 4096 || !ib_duck_utf8(name->ptr, name->len))
            return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid variadic parameter");
        if (kind == DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_VARIADIC) {
            if (d->kwargs) return ib_duck_error(err, "duplicate named variadic parameter");
            d->kwargs = true;
        } else {
            if (d->varargs) return ib_duck_error(err, "duplicate positional variadic parameter");
            d->varargs = ib_retain(ib_logical(type));
            if (table) d->skipped = "variadic table parameters";
        }
        return OK;
    }
    if (!named && !positional && kind != DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD)
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid parameter kind");
    // Callers cannot override named defaults on native scalar or aggregate
    // functions. Publish their positional form only when all defaults exist.
    if (!table && ((value && !named) || (named && (!value || ib_logical(type)->kind == IB_ANY))))
        d->skipped = "non-table parameters with names or defaults";
    size_t count = d->fn.desc.argc;
    if (count == (d->fn.desc.kind == IB_TABLE ? IB_MAX_DYNAMIC_ARGS : IB_MAX_ARGS)) return unsupported(err, "too many DuckDB function parameters");
    module *m = d->fn.context->internal_ptr;
    if (!name || name->len >= 4096 || (table && !positional && !name->len) ||
        (name->len && (!name->ptr || memchr(name->ptr, 0, name->len))))
        return unsupported(err, "invalid DuckDB parameter name");
    DUCKDB_V2_ERROR status = m->api.duckdb_v2_validate_utf8(name, err);
    if (status) return status;
    uint64_t tag = ib_logical(type)->kind == IB_ANY ? IB_ANY : ib_duck_type_id(d->fn.registry, type);
    if (!tag) return unsupported(err, "unsupported DuckDB parameter type");
    if (value && (table || (named && !d->skipped))) {
        type_handle actual = NULL;
        bool same = false;
        status = m->api.duckdb_v2_value_get_logical_type(value, &actual, err);
        if (status) return status;
        status = m->api.duckdb_v2_logical_type_is_equal(type, actual, &same, err);
        m->api.duckdb_v2_logical_type_destroy(&actual);
        if (status) return status;
        if (!same && tag != IB_ANY) return unsupported(err, "DuckDB parameter defaults must have the declared type");
    }
    char *copy = malloc(name->len + 1);
    if (!copy) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot copy parameter name");
    if (name->len) memcpy(copy, name->ptr, name->len);
    copy[name->len] = 0;
    duckdb_v2_value_handle saved = value ? ib_duck_value_copy(value) : NULL;
    if (value && !saved) {
        free(copy);
        return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot copy parameter default");
    }

    // DuckDB groups parameters by kind, preserving declaration order within each group.
    ib_duck_table *scan = &d->scan;
    size_t at = named ? count : positional ? scan->positional_only++ : scan->desc.positional;
    if (!named) ++scan->desc.positional;
    if (at < count) {
        memmove(d->fn.arguments + at + 1, d->fn.arguments + at, (count - at) * sizeof(d->fn.arguments[0]));
        memmove(d->args + at + 1, d->args + at, (count - at) * sizeof(d->args[0]));
        memmove(d->parameters + at + 1, d->parameters + at, (count - at) * sizeof(d->parameters[0]));
        memmove(scan->defaults + at + 1, scan->defaults + at, (count - at) * sizeof(scan->defaults[0]));
    }
    d->parameters[at] = (duckdb_v2_identifier_t){copy, name->len};
    d->fn.arguments[at] = ib_retain(ib_logical(type));
    d->args[at] = tag;
    scan->defaults[at] = saved;
    ++d->fn.desc.argc;
    return OK;
}

static DUCKDB_V2_ERROR function_signature_set_return_type(signature_handle sig, type_handle type, error_handle *err) {
    definition *d = sig ? sig->internal_ptr : NULL;
    if (!d || d->registered || !type) return ib_duck_error(err, "invalid DuckDB return type");
    uint64_t tag = d->fn.desc.kind == IB_SCALAR && ib_logical(type)->kind == IB_ANY
                       ? IB_ANY : ib_duck_type_id(d->fn.registry, type);
    if (!tag) return unsupported(err, "unsupported DuckDB return type");
    ib_release(d->fn.result);
    d->fn.result = ib_retain(ib_logical(type));
    d->fn.desc.result = tag;
    return OK;
}

// Iceblood's function descriptors have no documentation fields. Accept the
// optional catalog annotations without retaining their borrowed strings.
static DUCKDB_V2_ERROR function_docs_set_description(docs_handle docs, const duckdb_v2_str *text, error_handle *err) {
    return docs && text && (text->ptr || !text->len) ? OK : ib_duck_error(err, "invalid DuckDB documentation");
}

static DUCKDB_V2_ERROR function_docs_add_example(docs_handle docs, const duckdb_v2_str *title,
                                                 const duckdb_v2_str *example, error_handle *err) {
    (void)title;
    return function_docs_set_description(docs, example, err);
}

bool ib_duck_same_identifier(duckdb_v2_identifier_t a, duckdb_v2_identifier_t b) {
    if (a.len != b.len) return false;
    for (idx_t i = 0; i < a.len; ++i) {
        unsigned char x = a.ptr[i], y = b.ptr[i];
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y) return false;
    }
    return true;
}

static DUCKDB_V2_ERROR add_function(module *m, definition *d, error_handle *err) {
    if (!m || !m->loading || d->fn.context != &m->context || !d->name ||
        (!d->fn.desc.result && d->fn.desc.kind != IB_TABLE))
        return ib_duck_error(err, "incomplete DuckDB function registration");
    for (size_t i = 0; i < d->fn.desc.argc; ++i) {
        for (size_t j = 0; j < i; ++j) {
            if (ib_duck_same_identifier(d->parameters[i], d->parameters[j]))
                return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "duplicate DuckDB parameter name");
        }
    }
    d->fn.positional = d->scan.desc.positional;
    d->fn.positional_only = d->scan.positional_only;
    if (d->varargs && d->fn.desc.argc != d->fn.positional)
        d->skipped = "variadic parameters with named defaults";
    if (d->skipped) {
        d->registered = true;
        return OK;
    }
    if (d->fn.desc.kind == IB_SCALAR) {
        DUCKDB_V2_ERROR status = ib_duck_scalar_prepare(&d->fn, err);
        if (status) return status;
    } else if (d->fn.desc.kind == IB_TABLE) {
        DUCKDB_V2_ERROR status = ib_duck_table_prepare(&d->scan, &d->fn, d->parameters, err);
        if (status) return status;
    } else {
        DUCKDB_V2_ERROR status = ib_duck_aggregate_prepare(&d->fn, err);
        if (status) return status;
    }
    d->registered = true;
    ++m->desc.base.count;
    return OK;
}

// The different handles have distinct C types even where the operations
// coincide. Never call a function pointer with a different prototype.
#define MUTABLE(h) \
    definition *d = (h) ? (h)->internal_ptr : NULL; \
    if (!d || d->registered) return ib_duck_error(err, "invalid or already registered DuckDB function")

#define BUILDERS(kind, tag) \
    typedef duckdb_v2_##kind##_function_handle kind##_handle; \
    static DUCKDB_V2_ERROR kind##_function_create(factory_handle factory, kind##_handle *out, error_handle *err) { \
        if (!out) return ib_duck_error(err, "missing DuckDB function output"); \
        definition *d = create(factory, tag, err); \
        if (!d) return DUCKDB_V2_ERROR_API; \
        *out = &d->kind; \
        return OK; \
    } \
    static DUCKDB_V2_ERROR kind##_function_destroy(kind##_handle *handle) { \
        if (handle && *handle) { \
            definition *d = (*handle)->internal_ptr; \
            if (!d->registered) release_user(d); \
            *handle = NULL; \
        } \
        return OK; \
    } \
    static DUCKDB_V2_ERROR kind##_function_get_signature(kind##_handle h, signature_handle *out, error_handle *err) { \
        MUTABLE(h); \
        if (!out) return ib_duck_error(err, "missing DuckDB signature output"); \
        *out = &d->signature; \
        return OK; \
    } \
    static DUCKDB_V2_ERROR kind##_function_get_docs(kind##_handle h, docs_handle *out, error_handle *err) { \
        MUTABLE(h); \
        if (!out) return ib_duck_error(err, "missing DuckDB documentation output"); \
        *out = &d->docs; \
        return OK; \
    } \
    static DUCKDB_V2_ERROR kind##_function_set_name(kind##_handle h, const duckdb_v2_identifier_t *name, \
                                                   error_handle *err) { \
        MUTABLE(h); \
        return set_name(d, name, err); \
    } \
    static DUCKDB_V2_ERROR kind##_function_set_user_data(kind##_handle h, duckdb_v2_opaque *user, error_handle *err) { \
        MUTABLE(h); \
        if (!user) return ib_duck_error(err, "missing DuckDB user data"); \
        release_user(d); \
        d->fn.user = *user; \
        *user = (duckdb_v2_opaque){0}; \
        return OK; \
    } \
    static DUCKDB_V2_ERROR extension_register_##kind##_function(module_handle m, kind##_handle h, error_handle *err) { \
        MUTABLE(h); \
        return add_function(m, d, err); \
    }

BUILDERS(scalar, IB_SCALAR)
BUILDERS(aggregate, IB_AGGREGATE)
BUILDERS(table, IB_TABLE)

#define PROPERTY(kind) \
    static DUCKDB_V2_ERROR kind##_function_set_property(kind##_handle h, DUCKDB_V2_FUNCTION_PROPERTY_KEY key, \
                                                      DUCKDB_V2_FUNCTION_PROPERTY_VALUE value, error_handle *err) { \
        MUTABLE(h); \
        return set_property(d, key, value, err); \
    }
PROPERTY(scalar)
PROPERTY(aggregate)

static DUCKDB_V2_ERROR table_function_set_projection_pushdown(table_handle h, bool enable, error_handle *err) {
    MUTABLE(h);
    // Always request all columns in declaration order.
    (void)enable;
    return OK;
}

#define CALLBACKS(X) \
    X(table, bind) \
    X(table, init_global) \
    X(table, init_local) \
    X(table, exec) \
    X(table, partition_data) \
    X(table, partitioning) \
    X(table, claim_batch) \
    X(table, get_bind_info) \
    X(table, progress) \
    X(scalar, resolve_types) \
    X(scalar, exec) \
    X(aggregate, size) \
    X(aggregate, init) \
    X(aggregate, update) \
    X(aggregate, combine) \
    X(aggregate, finalize) \
    X(aggregate, destroy)

#define table_target scan
#define scalar_target fn
#define aggregate_target fn
#define SET_CALLBACK(kind, phase) \
    static DUCKDB_V2_ERROR kind##_function_set_##phase##_callback( \
        kind##_handle h, duckdb_v2_##kind##_function_##phase##_callback_fn callback, error_handle *err) { \
        MUTABLE(h); \
        d->kind##_target.phase = callback; \
        return OK; \
    }

CALLBACKS(SET_CALLBACK)

#define BIND_CALLBACKS(X) \
    X(scalar, bind) \
    X(scalar, init) \
    X(aggregate, bind)
#define SET_BIND_CALLBACK(kind, phase) \
    static DUCKDB_V2_ERROR kind##_function_set_##phase##_callback( \
        kind##_handle h, duckdb_v2_##kind##_function_##phase##_callback_fn callback, error_handle *err) { \
        MUTABLE(h); \
        d->fn.kind##_##phase = callback; \
        return OK; \
    }
BIND_CALLBACKS(SET_BIND_CALLBACK)

static DUCKDB_V2_ERROR copy_text(char **target, const duckdb_v2_str *text, error_handle *err) {
    if (!text || !text->len || text->len >= 1u << 20 || !ib_duck_utf8(text->ptr, text->len) ||
        memchr(text->ptr, 0, text->len)) return ib_duck_error(err, "invalid DuckDB registration text");
    char *copy = malloc(text->len + 1);
    if (!copy) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot copy registration text");
    memcpy(copy, text->ptr, text->len);
    copy[text->len] = 0;
    free(*target);
    *target = copy;
    return OK;
}

typedef duckdb_v2_multi_file_function_handle multi_handle;

static DUCKDB_V2_ERROR multi_file_function_create(factory_handle factory, multi_handle *out, error_handle *err) {
    if (!out) return ib_duck_error(err, "missing DuckDB multi-file function output");
    definition *d = create(factory, IB_TABLE, err);
    if (!d) return DUCKDB_V2_ERROR_API;
    *out = &d->multi_file;
    return OK;
}

static DUCKDB_V2_ERROR multi_file_function_set_name(multi_handle h, duckdb_v2_str *name, error_handle *err) {
    MUTABLE(h);
    return set_name(d, name, err);
}

static DUCKDB_V2_ERROR multi_file_function_set_single_file_function(multi_handle h, duckdb_v2_str *name,
                                                                    error_handle *err) {
    MUTABLE(h);
    return copy_text(&d->single_file, name, err);
}

static DUCKDB_V2_ERROR multi_file_function_set_reader_type(multi_handle h, duckdb_v2_str *type, error_handle *err) {
    MUTABLE(h);
    return copy_text(&d->reader_type, type, err);
}

static DUCKDB_V2_ERROR multi_file_function_set_file_extension(multi_handle h, duckdb_v2_str *ext, error_handle *err) {
    MUTABLE(h);
    return copy_text(&d->extension, ext, err);
}

static DUCKDB_V2_ERROR multi_file_function_destroy(multi_handle *h) {
    if (h) *h = NULL;
    return OK;
}

static DUCKDB_V2_ERROR extension_register_multi_file_function(module_handle m, multi_handle h, error_handle *err) {
    MUTABLE(h);
    if (!m || !m->loading || d->fn.context != &m->context || !d->name || !d->single_file)
        return ib_duck_error(err, "incomplete DuckDB multi-file registration");
    duckdb_v2_str name = {d->single_file, strlen(d->single_file)};
    for (definition *single = m->definitions; single; single = single->next) {
        if (!single->registered || single->skipped || single->fn.desc.kind != IB_TABLE || single->scan.multi_file ||
            !ib_duck_same_identifier(name, (duckdb_v2_str){single->name, strlen(single->name)})) continue;
        if (single->fn.positional != 1 || (single->args[0] != IB_VARCHAR && single->args[0] != IB_ANY)) continue;
        // Share the frozen reader, including the callback owner, until shutdown.
        // Only the outer signature also accepts a list of path patterns.
        d->borrowed = d->registered = true;
        d->scan = single->scan;
        d->fn = single->fn;
        memcpy(d->args, single->args, sizeof(d->args));
        d->args[0] = IB_ANY;
        d->fn.desc.args = d->args;
        d->fn.desc.name = d->name;
        d->fn.desc.user = &d->scan.desc;
        d->scan.desc.user = &d->scan;
        d->scan.fn = &d->fn;
        d->scan.multi_file = true;
        d->scan.extension = d->extension;
        d->scan.reader_type = d->reader_type ? d->reader_type : d->name;
        ++m->desc.base.count;
        return OK;
    }
    return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "missing or incompatible single-file reader");
}

typedef duckdb_v2_macro_function_handle macro_handle;

static DUCKDB_V2_ERROR macro_function_create(factory_handle factory, DUCKDB_V2_MACRO_FUNCTION_TYPE kind,
                                              macro_handle *out, error_handle *err) {
    if (!out || (kind != DUCKDB_V2_MACRO_FUNCTION_TYPE_TABLE && kind != DUCKDB_V2_MACRO_FUNCTION_TYPE_SCALAR))
        return ib_duck_error(err, "invalid macro type or output");
    definition *d = create(factory, 0, err);
    if (!d) return DUCKDB_V2_ERROR_API;
    d->table_macro = kind == DUCKDB_V2_MACRO_FUNCTION_TYPE_TABLE;
    *out = &d->macro;
    return OK;
}

static DUCKDB_V2_ERROR macro_function_set_name(macro_handle h, const duckdb_v2_str *name, error_handle *err) {
    MUTABLE(h);
    return set_name(d, name, err);
}

static DUCKDB_V2_ERROR macro_function_set_body(macro_handle h, const duckdb_v2_str *text, error_handle *err) {
    MUTABLE(h);
    return copy_text(&d->body, text, err);
}

static DUCKDB_V2_ERROR macro_function_get_signature(macro_handle h, signature_handle *out, error_handle *err) {
    MUTABLE(h);
    if (!out) return ib_duck_error(err, "missing macro signature output");
    *out = &d->signature;
    return OK;
}

static DUCKDB_V2_ERROR macro_function_get_docs(macro_handle h, docs_handle *out, error_handle *err) {
    MUTABLE(h);
    if (!out) return ib_duck_error(err, "missing macro documentation output");
    *out = &d->docs;
    return OK;
}

static DUCKDB_V2_ERROR macro_function_destroy(macro_handle *h) {
    if (h) *h = NULL;
    return OK;
}

static bool append(ib_writer *sql, const char *text) {
    return ib_write(sql, text, strlen(text));
}

static bool identifier(ib_writer *sql, const char *name) {
    if (!append(sql, "\"")) return false;
    for (; *name; ++name) {
        if (!ib_write_u8(sql, *name) || (*name == '"' && !ib_write_u8(sql, '"'))) return false;
    }
    return append(sql, "\"");
}

static DUCKDB_V2_ERROR extension_register_macro_function(module_handle m, macro_handle h, error_handle *err) {
    MUTABLE(h);
    if (!m || !m->loading || d->fn.context != &m->context || !d->name || !d->body || d->fn.result)
        return ib_duck_error(err, "incomplete or invalid macro registration");
    for (idx_t i = 0; i < d->fn.desc.argc; ++i) {
        if (d->args[i] != IB_ANY || d->scan.defaults[i]) {
            d->skipped = "macro parameters with types or defaults";
            d->registered = true;
            return OK;
        }
    }
    const ib_host *host = m->host;
    if (!host || host->size < offsetof(ib_host, extract) + sizeof(host->extract) || !host->extract || !host->query)
        return unsupported(err, "macro registration requires host SQL");
    ib_writer sql = {0};
    bool ok = append(&sql, "create macro ") && identifier(&sql, d->name) && append(&sql, "(");
    for (idx_t i = 0; ok && i < d->fn.desc.argc; ++i)
        ok = (!i || append(&sql, ", ")) && identifier(&sql, d->parameters[i].ptr);
    if (!ok || !append(&sql, d->table_macro ? ") as table " : ") as ") || !append(&sql, d->body)) {
        free(sql.data);
        return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate macro SQL");
    }
    char message[IB_ERROR_SIZE] = {0};
    ib_query_result result = {0};
    ok = host->extract(host->user, (const char *)sql.data, sql.size, &result, message) && result.count == 1;
    if (result.release) result.release(result.owner);
    if (ok) {
        result = (ib_query_result){0};
        ok = host->query(host->user, (const char *)sql.data, sql.size, &result, message);
        if (result.release) result.release(result.owner);
    }
    free(sql.data);
    if (!ok) return ib_duck_error(err, *message ? message : "macro must contain one statement");
    d->registered = true;
    return OK;
}

static void fill_api(duckdb_ext_api_v2 *api) {
    *api = defaults;
#define INSTALL(name) api->duckdb_v2_##name = name
    INSTALL(context_get_factory);
    INSTALL(multi_file_function_create);
    INSTALL(multi_file_function_set_name);
    INSTALL(multi_file_function_set_single_file_function);
    INSTALL(multi_file_function_set_reader_type);
    INSTALL(multi_file_function_set_file_extension);
    INSTALL(multi_file_function_destroy);
    INSTALL(extension_register_multi_file_function);
    INSTALL(macro_function_create);
    INSTALL(macro_function_set_name);
    INSTALL(macro_function_set_body);
    INSTALL(macro_function_get_signature);
    INSTALL(macro_function_get_docs);
    INSTALL(macro_function_destroy);
    INSTALL(extension_register_macro_function);
    INSTALL(custom_type_create);
    INSTALL(custom_type_set_name);
    INSTALL(custom_type_set_base_type);
    INSTALL(custom_type_destroy);
    INSTALL(extension_register_custom_type);
    INSTALL(library_version);
    INSTALL(error_info_destroy);
    INSTALL(error_info_get_code);
    INSTALL(error_info_set_code);
    INSTALL(error_info_get_text);
    INSTALL(error_info_get_raw_text);
    INSTALL(error_info_set_text);
    ib_duck_types_api(api);
    ib_duck_tables_api(api);
    ib_duck_callbacks_api(api);
    ib_duck_arrow_api(api);
    ib_duck_config_api(api);
    ib_duck_copy_api(api);
    ib_duck_files_api(api);
    INSTALL(function_signature_add_parameter);
    INSTALL(function_signature_set_return_type);
    INSTALL(function_docs_set_description);
    INSTALL(function_docs_add_example);
    api->duckdb_v2_function_docs_add_category = function_docs_set_description;
#define INSTALL_BUILDERS(kind) \
    INSTALL(kind##_function_create); \
    INSTALL(kind##_function_destroy); \
    INSTALL(kind##_function_get_signature); \
    INSTALL(kind##_function_get_docs); \
    INSTALL(kind##_function_set_name); \
    INSTALL(kind##_function_set_user_data); \
    INSTALL(extension_register_##kind##_function)
    INSTALL_BUILDERS(scalar);
    INSTALL_BUILDERS(aggregate);
    INSTALL_BUILDERS(table);
    INSTALL(scalar_function_set_property);
    INSTALL(aggregate_function_set_property);
    INSTALL(table_function_set_projection_pushdown);
#define INSTALL_CALLBACK(kind, phase) INSTALL(kind##_function_set_##phase##_callback);
    CALLBACKS(INSTALL_CALLBACK)
    BIND_CALLBACKS(INSTALL_CALLBACK)
    ib_duck_vectors_api(api);
    ib_duck_aggregates_api(api);
}

// ExtensionGetAPIV2 uses the exact engine version in the unstable footer.
// The entrypoint may pass a build tag, a bare version or a null pointer.
static const void *get_api(module_handle m, const char *version) {
    (void)version;
    if (!m || !m->loading || m->requested) {
        unsupported(NULL, "unexpected DuckDB API request");
        return NULL;
    }
    m->requested = true;
    return &m->api;
}

static void close_module(void *user) {
    module *m = user;
    // Destructors can own other function builders. Keep all handles live
    // until the last extension callback and library finalizer have returned.
    for (definition *d = m->definitions; d; d = d->next) {
        if (!d->borrowed) release_user(d);
    }
    ib_duck_copy_release(m->copies);
    ib_duck_config_release(&m->settings);
    if (m->library) dlclose(m->library);
    ib_duck_copy_destroy(m->copies);
    ib_duck_config_destroy(&m->settings);
    while (m->definitions) {
        definition *d = m->definitions;
        m->definitions = d->next;
        for (size_t i = 0; !d->borrowed && i < d->fn.desc.argc; ++i) {
            ib_release(d->fn.arguments[i]);
            ib_duck_value_destroy(&d->scan.defaults[i]);
            free((void *)d->parameters[i].ptr);
        }
        ib_release(d->fn.result);
        free(d->single_file);
        free(d->reader_type);
        free(d->extension);
        ib_release(d->varargs);
        free(d->arities);
        free(d->body);
        free(d->name);
        free(d);
    }
    for (size_t i = 0; i < m->alias_count; ++i) ib_release(m->aliases[i]);
    ib_registry_clear(&m->registry);
    free(m->functions);
    free(m);
}

#if defined(__APPLE__)
#define OS "osx"
#elif defined(__linux__)
#define OS "linux"
#else
#error DuckDB adapter requires macOS or Linux
#endif

#if defined(__aarch64__) || defined(__arm64__)
#define ARCH "arm64"
#elif defined(__x86_64__)
#define ARCH "amd64"
#else
#error Unsupported DuckDB extension architecture
#endif

#if defined(__linux__) && !defined(__GLIBC__)
#define PLATFORM OS "_" ARCH "_musl"
#else
#define PLATFORM OS "_" ARCH
#endif

// DuckDB's scripts/append_metadata.cmake stores eight 32-byte fields in
// reverse order, followed by 256 signature bytes. Match the ABI, not trust:
// as for every native extension, the caller must trust the executable.
static bool matches(const char field[32], const char *expected) {
    size_t len = strlen(expected);
    return len <= 32 && !memcmp(field, expected, len) && !memcmp(field + len, (char[32]){0}, 32 - len);
}

static bool metadata(module *m, const char *path, char *error) {
    char fields[8][32];
    FILE *file = fopen(path, "rb");
    if (!file) {
        snprintf(error, IB_ERROR_SIZE, "cannot open DuckDB extension: %s", path);
        return false;
    }
    bool read_ok = !fseek(file, -512, SEEK_END) && fread(fields, 1, sizeof(fields), file) == sizeof(fields);
    fclose(file);
    if (!read_ok || !matches(fields[7], "4"))
        snprintf(error, IB_ERROR_SIZE, "invalid DuckDB extension metadata");
    else if (!matches(fields[3], "C_STRUCT_UNSTABLE"))
        snprintf(error, IB_ERROR_SIZE, "expected DuckDB C_STRUCT_UNSTABLE extension");
    else if (!matches(fields[5], VERSION))
        snprintf(error, IB_ERROR_SIZE, "expected DuckDB " VERSION " extension, got %.32s", fields[5]);
    else if (!matches(fields[6], PLATFORM))
        snprintf(error, IB_ERROR_SIZE, "expected DuckDB platform " PLATFORM ", got %.32s", fields[6]);
    else {
        if (fields[4][0]) memcpy(m->version, fields[4], 32);
        return true;
    }
    return false;
}

// Native functions have a fixed arity. Expand a variadic signature only
// when ordinary overloads cannot collide with one of its arities. The
// original definition owns all types, callback data and parameter names.
static bool expand_variadic(module *m, definition *d, char *error) {
    duckdb_v2_str name = {d->name, strlen(d->name)};
    for (definition *other = m->definitions; other; other = other->next) {
        if (other != d && other->registered && other->fn.desc.kind == d->fn.desc.kind &&
            ib_duck_same_identifier(name, (duckdb_v2_str){other->name, strlen(other->name)})) {
            d->skipped = "overloaded variadic functions";
            --m->desc.base.count;
            return true;
        }
    }
    idx_t fixed = d->fn.positional;
    if (fixed == IB_MAX_ARGS) return true;
    uint64_t tag = d->varargs->kind == IB_ANY ? IB_ANY : ib_duck_type_id(&m->registry, &d->varargs->handle);
    if (!tag) {
        snprintf(error, IB_ERROR_SIZE, "unsupported DuckDB variadic type");
        return false;
    }
    d->arities = calloc(IB_MAX_ARGS - fixed, sizeof(*d->arities));
    if (!d->arities) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB overloads");
        return false;
    }
    for (idx_t i = fixed; i < IB_MAX_ARGS; ++i) {
        d->args[i] = tag;
        d->fn.arguments[i] = d->varargs;
        d->parameters[i] = (duckdb_v2_str){"", 0};
        ib_duck_function *fn = &d->arities[i - fixed];
        *fn = d->fn;
        fn->variadic = i + 1 - fixed;
        fn->desc.argc = i + 1;
        fn->desc.user = fn;
        ++m->desc.base.count;
    }
    return true;
}

static bool load(module *m, const char *path, char *error) {
    const char *base = path ? strrchr(path, '/') : NULL;
    if (!base || path[0] == '@' || !strncmp(path, "//", 2) || strstr(path, "://")) {
        snprintf(error, IB_ERROR_SIZE, "expected an explicit DuckDB extension path such as ./example.duckdb_extension");
        return false;
    }
    ++base;
    const char *suffix = strrchr(base, '.');
    if (!suffix || suffix == base || (size_t)(suffix - base) >= sizeof(m->name)) {
        snprintf(error, IB_ERROR_SIZE, "invalid DuckDB extension filename");
        return false;
    }
    memcpy(m->name, base, suffix - base);
    memcpy(m->version, VERSION, sizeof(VERSION));
    if (strcmp(suffix, ".duckdb_extension")) {
        snprintf(error, IB_ERROR_SIZE, "expected a packaged .duckdb_extension file");
        return false;
    }
    if (!metadata(m, path, error)) return false;

    int mode = RTLD_NOW | RTLD_LOCAL;
#ifdef RTLD_FIRST
    mode |= RTLD_FIRST;
#endif
    m->library = dlopen(path, mode);
    if (!m->library) {
        snprintf(error, IB_ERROR_SIZE, "cannot load DuckDB extension: %s", dlerror());
        return false;
    }
    char symbol[sizeof(m->name) + sizeof("_init_c_api_v2")];
    snprintf(symbol, sizeof(symbol), "%s_init_c_api_v2", m->name);
    void (*entry)(duckdb_v2_extension_input *) = (void (*)(duckdb_v2_extension_input *))dlsym(m->library, symbol);
    if (!entry) {
        snprintf(error, IB_ERROR_SIZE, "missing DuckDB C v2 entry point %s", symbol);
        return false;
    }

    fill_api(&m->api);
    m->context.internal_ptr = m;
    m->factory.internal_ptr = m;
    m->file_system.internal_ptr = m;
    if (!ib_duck_config_init(&m->settings, &m->context, &m->factory, &m->api)) {
        snprintf(error, IB_ERROR_SIZE, "cannot initialize DuckDB configuration");
        return false;
    }
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    duckdb_v2_extension_input input = {get_api, m, &m->context, &err};
    m->loading = true;
    entry(&input);
    m->loading = m->settings.loading = false;
    if (!ib_duck_finish(&(ib_call){.error = error}, &err)) return false;
    size_t copies = ib_duck_copy_functions(m->copies, &m->context, NULL);
    m->desc.base.count += copies;
    for (definition *d = m->definitions; d; d = d->next) {
        if (!d->registered || d->skipped) continue;
        if (d->varargs && !expand_variadic(m, d, error)) return false;
        if (d->kwargs && !d->skipped)
            fprintf(stderr, "DuckDB partial: %s: %s: extra named arguments unavailable\n", m->name, d->name);
    }
    for (definition *d = m->definitions; d; d = d->next) {
        if (!d->registered || !d->skipped) continue;
        if (!m->desc.base.count) {
            snprintf(error, IB_ERROR_SIZE, "unsupported DuckDB signature %.200s: %s", d->name, d->skipped);
            return false;
        }
        fprintf(stderr, "DuckDB partial: %s: %s: unsupported %s\n", m->name, d->name, d->skipped);
    }
    if (!m->requested || !m->desc.base.count) {
        snprintf(error, IB_ERROR_SIZE, "DuckDB extension registered no functions");
        return false;
    }
    m->functions = calloc(m->desc.base.count, sizeof(*m->functions));
    if (!m->functions) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB extension descriptors");
        return false;
    }
    size_t i = m->desc.base.count - copies;
    if (copies) ib_duck_copy_functions(m->copies, &m->context, m->functions + i);
    for (definition *d = m->definitions; d; d = d->next) {
        if (!d->registered || d->skipped || !d->fn.desc.kind) continue;
        if (d->arities) {
            for (idx_t n = IB_MAX_ARGS - d->fn.positional; n; --n)
                m->functions[--i] = d->arities[n - 1].desc;
        }
        m->functions[--i] = d->fn.desc;
        // The native SQL signature exposes only positional arguments for
        // scalars and aggregates. Their bind callbacks see all defaults.
        if (d->fn.desc.kind != IB_TABLE) m->functions[i].argc = d->fn.positional;
    }
    m->desc.base.functions = m->functions;
    return true;
}

DUCKDB_EXTENSION_API const ib_extension *iceblood_extension_init_host_v1(uint64_t abi, const char *config,
                                                                        char error[IB_ERROR_SIZE], const ib_host *host) {
    if (abi != IB_ABI_V1) {
        snprintf(error, IB_ERROR_SIZE, "unsupported Iceblood extension ABI");
        return NULL;
    }
    module *m = calloc(1, sizeof(*m));
    if (!m) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB extension");
        return NULL;
    }
    m->desc.base = (ib_extension){.abi = abi, .size = sizeof(ib_extension), .name = m->name,
                                  .version = m->version, .user = m, .close = close_module};
    m->host = host;
    if (!load(m, config, error)) {
        close_module(m);
        return NULL;
    }
    m->host = NULL;
    if (m->registry.count) {
        m->desc.base.size = sizeof(m->desc);
        m->desc.type_count = m->registry.count;
        m->desc.types = m->registry.types;
    }
    return &m->desc.base;
}

DUCKDB_EXTENSION_API const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config,
                                                                   char error[IB_ERROR_SIZE]) {
    return iceblood_extension_init_host_v1(abi, config, error, NULL);
}
