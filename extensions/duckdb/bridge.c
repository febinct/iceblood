// The unstable DuckDB 2.0 C API, hosted by an ordinary Iceblood extension.
#include "bridge.h"
#include "cast_name.h"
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
#include <math.h>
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
    struct _duckdb_v2_pragma_function pragma;
    struct _duckdb_v2_cast_function cast;
    duckdb_v2_cast_function_exec_callback_fn cast_exec;
    int64_t cast_cost;
    duckdb_v2_pragma_function_exec_callback_fn pragma_exec;
    duckdb_v2_pragma_function_query_callback_fn pragma_query;
    struct _duckdb_v2_multi_file_function multi_file;
    char *single_file, *reader_type, *extension;
    char *body;
    bool table_macro;
    struct _duckdb_v2_scalar_function scalar;
    struct _duckdb_v2_aggregate_function aggregate;
    struct _duckdb_v2_function_signature signature;
    struct _duckdb_v2_function_docs docs;
    char *name;
    bool registered, borrowed;
    logical *varargs, *kwargs;
    const char *skipped;
} definition;

typedef struct custom_type {
    struct _duckdb_v2_custom_type handle;
    module *owner;
    char *name;
    logical *base;
} custom_type;

typedef struct replacement {
    struct _duckdb_v2_replacement_scan handle;
    struct replacement *next, *next_registered;
    module *owner;
    duckdb_v2_replacement_scan_callback_fn callback;
    duckdb_v2_opaque user;
    bool registered;
} replacement;

struct _duckdb_extension_info {
    ib_extension_with_types desc;
    ib_registry registry;
    void *library;
    char name[256], version[33];
    struct _duckdb_v2_context context;
    duckdb_v2_factory_handle factory;
    duckdb_ext_api_v2 api;
    ib_duck_config settings;
    ib_duck_copy *copies;
    struct _duckdb_v2_file_system file_system;
    const ib_host *host;
    bool requested, loading, macros, pragmas;
    replacement *scans, *first_scan, *last_scan;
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
    module *m = ib_factory_module(factory);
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
    t->owner = ib_factory_module(factory);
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
    logical *previous = ib_lookup_alias(m->factory, &name);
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
    return m ? m->factory : NULL;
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
    module *m = ib_factory_module(factory);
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
    d->pragma.internal_ptr = d;
    d->cast.internal_ptr = d;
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
        if (value != DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT &&
            value != DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT_WITHIN_QUERY &&
            value != DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE) break;
        *flags &= ~(IB_VOLATILE | IB_STATEMENT_STABLE);
        if (value == DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE) *flags |= IB_VOLATILE;
        if (value == DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT_WITHIN_QUERY) *flags |= IB_STATEMENT_STABLE;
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
            d->kwargs = ib_retain(ib_logical(type));
        } else {
            if (d->varargs) return ib_duck_error(err, "duplicate positional variadic parameter");
            d->varargs = ib_retain(ib_logical(type));
        }
        return OK;
    }
    if (!named && !positional && kind != DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD)
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "invalid parameter kind");
    size_t count = d->fn.desc.argc;
    if (count == IB_MAX_DYNAMIC_ARGS) return unsupported(err, "too many DuckDB function parameters");
    module *m = d->fn.context->internal_ptr;
    if (!name || name->len >= 4096 || (named && !name->len) ||
        (name->len && (!name->ptr || memchr(name->ptr, 0, name->len))))
        return unsupported(err, "invalid DuckDB parameter name");
    DUCKDB_V2_ERROR status = m->api.duckdb_v2_validate_utf8(name, err);
    if (status) return status;
    logical *param = ib_logical(type);
    uint64_t tag = param->kind == IB_ANY ? IB_ANY :
                   param->kind == IB_LIST && !param->stride && param->fields[0].child->kind == IB_ANY
                       ? IB_ANY_LIST : ib_duck_type_id(d->fn.registry, type);
    if (!tag) return unsupported(err, "unsupported DuckDB parameter type");
    // A SQL macro casts its default during expansion. Native callbacks
    // must see the declared storage, including for a typed NULL.
    bool convert = false;
    if (value && d->fn.desc.kind && !ib_any_parameter(tag)) {
        type_handle actual = NULL;
        status = ib_value_type(value, &actual, err);
        if (status) return status;
        convert = !ib_same_type(ib_logical(type), ib_logical(actual));
        ib_release(ib_logical(actual));
    }
    char *copy = malloc(name->len + 1);
    if (!copy) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot copy parameter name");
    if (name->len) memcpy(copy, name->ptr, name->len);
    copy[name->len] = 0;
    duckdb_v2_value_handle saved = NULL;
    if (convert) {
        status = m->api.duckdb_v2_value_cast(m->factory, value, type, &saved, err);
        if (status) {
            free(copy);
            return status;
        }
    } else if (value) saved = ib_duck_value_copy(value);
    if (value && !saved) {
        free(copy);
        return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot copy parameter default");
    }

    // DuckDB groups parameters by kind, preserving declaration order within each group.
    ib_duck_table *scan = &d->scan;
    size_t at = named ? count : positional ? scan->positional_only++ : scan->signature.base.positional;
    if (!named) ++scan->signature.base.positional;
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

#include "pragma.h"

static DUCKDB_V2_ERROR add_function(module *m, definition *d, error_handle *err) {
    bool pragma = d->fn.desc.kind == PRAGMA_KIND;
    if (!m || !m->loading || d->fn.context != &m->context || !d->name ||
        (!d->fn.desc.result && d->fn.desc.kind != IB_TABLE && !pragma))
        return ib_duck_error(err, "incomplete DuckDB function registration");
    for (size_t i = 0; i < d->fn.desc.argc; ++i) {
        for (size_t j = 0; j < i; ++j) {
            if (d->parameters[i].len && ib_duck_same_identifier(d->parameters[i], d->parameters[j]))
                return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "duplicate DuckDB parameter name");
        }
    }
    if (pragma) {
        if (d->fn.result || (!d->pragma_exec == !d->pragma_query))
            return ib_duck_error(err, "a DuckDB pragma requires one callback and no result type");
        for (idx_t i = 0; i < d->fn.desc.argc; ++i)
            if (!pragma_type(d->args[i])) d->skipped = "PRAGMA parameter type";
        if ((d->varargs && !pragma_type(d->varargs->kind)) || (d->kwargs && !pragma_type(d->kwargs->kind)))
            d->skipped = "variadic PRAGMA type";
    }
    d->fn.positional = d->scan.signature.base.positional;
    d->fn.positional_only = d->scan.positional_only;
    // Publish one signature. The host expands the final positional slot
    // before named-only arguments. DuckDB's callback counts exclude it.
    if (d->varargs) {
        DUCKDB_V2_ERROR status = function_signature_add_parameter(&d->signature, &(duckdb_v2_str){"", 0},
            &d->varargs->handle, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD, err);
        if (status) return status;
        d->fn.desc.flags |= IB_VARIADIC;
    }
    if (d->kwargs) {
        logical *any = ib_leaf(IB_ANY);
        if (!any) return ib_duck_error(err, "cannot allocate DuckDB keyword type");
        DUCKDB_V2_ERROR status = function_signature_add_parameter(&d->signature, &(duckdb_v2_str){"**kwargs", 8},
            &any->handle, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY, err);
        ib_release(any);
        if (status) return status;
        d->fn.kwargs = d->kwargs;
        d->scan.signature.options = UINT64_C(1) << (d->fn.desc.argc - 1);
        d->scan.signature.base.optional = d->scan.signature.options;
        if (!pragma && d->kwargs->kind != IB_ANY)
            fprintf(stderr, "DuckDB partial: %s: %s: keyword values must match their declared type\n", m->name, d->name);
    }
    ib_dynamic_table *params = &d->scan.signature.base;
    params->user = &d->fn;
    for (idx_t i = 0; i < d->fn.desc.argc; ++i) {
        if (i >= d->fn.positional_only && d->parameters[i].len) {
            d->scan.names[i] = d->parameters[i].ptr;
            params->names = d->scan.names;
        }
        value_handle value = d->scan.defaults[i];
        if (!value) {
            if (i < d->fn.positional && i > d->fn.positional_only && d->scan.defaults[i - 1])
                return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "required DuckDB parameter follows a default");
            continue;
        }
        params->optional |= UINT64_C(1) << i;
        bool null;
        DUCKDB_V2_ERROR status = m->api.duckdb_v2_value_is_null(value, &null, err);
        if (status) return status;
        if (null) d->fn.null_defaults |= UINT64_C(1) << i;
        d->fn.default_tags[i] = d->args[i];
        if (ib_any_parameter(d->args[i])) {
            type_handle actual = NULL;
            status = ib_value_type(value, &actual, err);
            if (status) return status;
            d->fn.default_tags[i] = ib_duck_type_id(d->fn.registry, actual);
            ib_release(ib_logical(actual));
            if (!d->fn.default_tags[i]) return unsupported(err, "unsupported DuckDB default type");
        }
    }
    if (d->fn.desc.kind != IB_TABLE && (params->names || params->optional)) {
        d->fn.desc.flags |= IB_PARAMETERS;
        d->fn.desc.user = &d->scan.signature;
    }
    if (d->skipped) {
        d->registered = true;
        return OK;
    }
    if (pragma) {
        d->registered = m->pragmas = true;
        return OK;
    }
    if (d->fn.desc.kind == IB_SCALAR) {
        DUCKDB_V2_ERROR status = ib_duck_scalar_prepare(&d->fn, err);
        if (status) return status;
    } else if (d->fn.desc.kind == IB_TABLE) {
        DUCKDB_V2_ERROR status = ib_duck_table_prepare(&d->scan, &d->fn, err);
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
BUILDERS(pragma, PRAGMA_KIND)

static DUCKDB_V2_ERROR pragma_function_set_query_callback(pragma_handle h,
        duckdb_v2_pragma_function_query_callback_fn callback, error_handle *err) {
    MUTABLE(h);
    d->pragma_query = callback;
    return OK;
}

static DUCKDB_V2_ERROR pragma_function_set_exec_callback(pragma_handle h,
        duckdb_v2_pragma_function_exec_callback_fn callback, error_handle *err) {
    MUTABLE(h);
    d->pragma_exec = callback;
    return OK;
}

// Custom casts cannot be published as ordinary scalar functions. Retain
// their types and user data under the same lifetime as skipped overloads.
typedef duckdb_v2_cast_function_handle cast_handle;
static DUCKDB_V2_ERROR cast_function_create(factory_handle factory, cast_handle *out, error_handle *err) {
    if (!out) return ib_duck_error(err, "missing DuckDB cast output");
    definition *d = create(factory, 0, err);
    if (!d) return DUCKDB_V2_ERROR_API;
    d->fn.desc.argc = 1;
    d->cast_cost = -1;
    *out = &d->cast;
    return OK;
}

static DUCKDB_V2_ERROR cast_function_set_source_type(cast_handle h, type_handle source, error_handle *err) {
    MUTABLE(h);
    if (!source) return ib_duck_error(err, "missing DuckDB cast source");
    ib_release(d->fn.arguments[0]);
    d->fn.arguments[0] = ib_retain(ib_logical(source));
    return OK;
}

static DUCKDB_V2_ERROR cast_function_set_target_type(cast_handle h, type_handle target, error_handle *err) {
    MUTABLE(h);
    if (!target) return ib_duck_error(err, "missing DuckDB cast target");
    ib_release(d->fn.result);
    d->fn.result = ib_retain(ib_logical(target));
    return OK;
}

static DUCKDB_V2_ERROR cast_function_set_user_data(cast_handle h, duckdb_v2_opaque *user, error_handle *err) {
    MUTABLE(h);
    return ib_duck_take_data(&d->fn.user, user, err);
}

static DUCKDB_V2_ERROR cast_function_set_implicit_cast_cost(cast_handle h, int64_t cost, error_handle *err) {
    MUTABLE(h);
    d->cast_cost = cost;
    return OK;
}

static DUCKDB_V2_ERROR cast_function_set_exec_callback(cast_handle h,
        duckdb_v2_cast_function_exec_callback_fn callback, error_handle *err) {
    MUTABLE(h);
    d->cast_exec = callback;
    return OK;
}

static bool concrete_type(logical *t) {
    if (!t || !t->kind || t->kind == IB_ANY) return false;
    for (idx_t i = 0; i < t->count; ++i)
        if (!concrete_type(t->fields[i].child)) return false;
    return true;
}

typedef struct {
    definition *cast;
    idx_t count;
    DUCKDB_V2_CAST_MODE mode;
    duckdb_v2_vector_handle input, output;
} cast_call;

#define CAST_GETTER(name, type, field) \
    static DUCKDB_V2_ERROR cast_function_exec_get_##name(duckdb_v2_cast_function_exec_info_handle info, \
                                                        type *out, error_handle *err) { \
        cast_call *ctx = info ? info->internal_ptr : NULL; \
        if (!ctx || !out) return ib_duck_error(err, "invalid DuckDB cast " #name " argument"); \
        *out = ctx->field; \
        return OK; \
    }
CAST_GETTER(user_data, void *, cast->fn.user.ptr)
CAST_GETTER(mode, DUCKDB_V2_CAST_MODE, mode)
CAST_GETTER(row_count, idx_t, count)
CAST_GETTER(input, duckdb_v2_vector_handle, input)
CAST_GETTER(output, duckdb_v2_vector_handle, output)
#undef CAST_GETTER

static int32_t invoke_cast(ib_call *call, DUCKDB_V2_CAST_MODE mode) {
    definition *d = call->user;
    cast_call ctx = {.cast = d, .count = call->count, .mode = mode};
    duckdb_v2_data_chunk_handle args = NULL;
    int32_t ok = 0;
    if (!ib_duck_input(call, &d->fn, &args) || !ib_duck_output(call, &d->fn, &ctx.output)) goto done;
    ctx.input = ib_duck_arg(args, 0);
    struct _duckdb_v2_cast_function_exec_info info = {&ctx};
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    d->cast_exec(&info, d->fn.context, &err);
    ok = ib_duck_finish(call, &err) && ib_duck_store(call, ctx.output);
done:
    ib_duck_free_vector(ctx.output);
    ib_duck_free_chunk(args);
    return ok;
}

static int32_t normal_cast(ib_call *call) { return invoke_cast(call, DUCKDB_V2_CAST_MODE_NORMAL); }
static int32_t try_cast(ib_call *call) { return invoke_cast(call, DUCKDB_V2_CAST_MODE_TRY); }

static DUCKDB_V2_ERROR extension_register_cast_function(module_handle m, cast_handle h, error_handle *err) {
    MUTABLE(h);
    if (!m || !m->loading || d->fn.context != &m->context || !d->cast_exec ||
        !concrete_type(d->fn.arguments[0]) || !concrete_type(d->fn.result))
        return ib_duck_error(err, "incomplete DuckDB cast registration");
    logical *from = d->fn.arguments[0], *to = d->fn.result;
    d->args[0] = ib_duck_type_id(&m->registry, &from->handle);
    d->fn.desc.result = ib_duck_type_id(&m->registry, &to->handle);
    char name[4096];
    if (!ib_cast_name(name, d->args[0] == IB_JSON ? NULL : from->alias,
                      d->fn.desc.result == IB_JSON ? NULL : to->alias, d->cast_cost))
        return ib_duck_error(err, "DuckDB cast aliases exceed the descriptor limit");
    DUCKDB_V2_ERROR status = set_name(d, &(duckdb_v2_str){name, strlen(name)}, err);
    if (status) return status;
    if (!d->args[0] || !d->fn.desc.result) d->skipped = "custom cast type";
    else {
        d->fn.desc.kind = IB_CAST;
        d->fn.desc.scalar = normal_cast;
        d->fn.desc.user = d;
        m->desc.base.count += 2;
    }
    d->registered = true;
    return OK;
}

static DUCKDB_V2_ERROR cast_function_destroy(cast_handle *h) {
    if (h && *h) {
        definition *d = (*h)->internal_ptr;
        if (!d->registered) release_user(d);
        *h = NULL;
    }
    return OK;
}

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

static DUCKDB_V2_ERROR table_function_set_filter_pushdown_callback(
    table_handle h, duckdb_v2_table_function_filter_pushdown_callback_fn callback, error_handle *err) {
    MUTABLE(h);
    // No predicates are offered to the scan. The host evaluates every
    // filter, including those whose columns are not projected by SELECT.
    (void)callback;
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
        if (single->varargs || single->kwargs || single->fn.positional != 1 || (single->args[0] != IB_VARCHAR && single->args[0] != IB_ANY)) continue;
        // Share the frozen reader, including the callback owner, until shutdown.
        // Only the outer signature also accepts a list of path patterns.
        d->borrowed = d->registered = true;
        d->scan = single->scan;
        d->fn = single->fn;
        memcpy(d->args, single->args, sizeof(d->args));
        d->args[0] = IB_ANY;
        d->fn.desc.args = d->args;
        d->fn.desc.name = d->name;
        d->fn.desc.user = &d->scan.signature.base;
        d->scan.signature.base.user = &d->scan;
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

// Type spelling comes from the logical type renderer. Custom aliases are
// catalog names, not SQL fragments, and can be local to this C extension.
static bool macro_type_supported(const logical *t) {
    if (t->alias) return false;
    for (idx_t i = 0; i < t->count; ++i)
        if (!macro_type_supported(t->fields[i].child)) return false;
    return true;
}

static bool macro_type(module *m, ib_writer *sql, logical *type) {
    idx_t len;
    if (!macro_type_supported(type) ||
        m->api.duckdb_v2_logical_type_to_text(&type->handle, NULL, 0, &len, NULL) || len >= (1u << 20)) return false;
    char *text = malloc(len + 1);
    if (!text) return false;
    bool ok = !m->api.duckdb_v2_logical_type_to_text(&type->handle, text, len + 1, &len, NULL) &&
              ib_write(sql, text, len);
    free(text);
    return ok;
}

static bool quoted(ib_writer *sql, const char *s, size_t length) {
    if (!append(sql, "'")) return false;
    for (size_t i = 0; i < length; ++i) {
        if (!s[i] || !ib_write_u8(sql, s[i]) || (s[i] == '\'' && !ib_write_u8(sql, '\''))) return false;
    }
    return append(sql, "'");
}

static bool macro_literal(module *m, ib_writer *sql, logical *type, value_handle value) {
    union { uint64_t u; int64_t i; double d; ib_string str; ib_wide wide; } cell;
    uint8_t valid;
    ib_vector out = {type->kind, &cell, &valid};
    if (!ib_duck_value_get(value, type, &out)) return false;
    if (!valid) return append(sql, "NULL");
    char number[64];
    switch (type->kind) {
    case IB_VARCHAR: return quoted(sql, cell.str.data, cell.str.size);
    case IB_BOOL: return append(sql, cell.u ? "true" : "false");
    case IB_TINYINT: case IB_SMALLINT: case IB_INTEGER: case IB_BIGINT:
        snprintf(number, sizeof(number), "%lld", (long long)cell.i);
        return append(sql, number);
    case IB_UTINYINT: case IB_USMALLINT: case IB_UINTEGER: case IB_UBIGINT:
        snprintf(number, sizeof(number), "%llu", (unsigned long long)cell.u);
        return append(sql, number);
    case IB_FLOAT: case IB_DOUBLE:
        if (!isfinite(cell.d)) return false;
        snprintf(number, sizeof(number), "%.17g", cell.d);
        return !strchr(number, ',') && append(sql, number);
    case IB_LIST: case IB_STRUCT: {
        bool list = type->kind == IB_LIST;
        idx_t n;
        if (m->api.duckdb_v2_value_get_child_count(value, &n, NULL) || (!list && n != type->count) ||
            !append(sql, list ? "[" : "{")) return false;
        for (idx_t i = 0; i < n; ++i) {
            member field = type->fields[list ? 0 : i];
            if (i && !append(sql, ", ")) return false;
            if (!list && (!quoted(sql, field.name, strlen(field.name)) || !append(sql, ": "))) return false;
            value_handle child = NULL;
            if (m->api.duckdb_v2_value_get_child(value, i, &child, NULL)) return false;
            bool ok = macro_literal(m, sql, field.child, child);
            ib_duck_value_destroy(&child);
            if (!ok) return false;
        }
        return append(sql, list ? "]" : "}");
    }
    default: return false;
    }
}

static bool macro_parameter(module *m, ib_writer *sql, logical *type, value_handle value) {
    bool any = type->kind == IB_ANY;
    if (!any && (!append(sql, " ") || !macro_type(m, sql, type))) return false;
    if (!value) return true;
    type_handle actual = NULL;
    if (ib_value_type(value, &actual, NULL)) return false;
    bool ok = append(sql, any ? " := (" : " := ") && macro_literal(m, sql, ib_logical(actual), value);
    // A typed parameter casts its default on expansion. ANY needs the
    // constant's original type even for a NULL, empty list or small BIGINT.
    if (ok && any) ok = append(sql, ")::") && macro_type(m, sql, ib_logical(actual));
    ib_release(ib_logical(actual));
    return ok;
}

static DUCKDB_V2_ERROR extension_register_macro_function(module_handle m, macro_handle h, error_handle *err) {
    MUTABLE(h);
    if (!m || !m->loading || d->fn.context != &m->context || !d->name || !d->body || d->fn.result)
        return ib_duck_error(err, "incomplete or invalid macro registration");
    const ib_host *host = m->host;
    if (!host || host->size < offsetof(ib_host, extract) + sizeof(host->extract) || !host->extract || !host->query)
        return unsupported(err, "macro registration requires host SQL");
    ib_writer sql = {0};
    bool ok = append(&sql, "create macro ") && identifier(&sql, d->name) && append(&sql, "(");
    for (idx_t i = 0; ok && i < d->fn.desc.argc; ++i) {
        ok = (!i || append(&sql, ", ")) && identifier(&sql, d->parameters[i].ptr);
        if (ok && !macro_parameter(m, &sql, d->fn.arguments[i], d->scan.defaults[i])) {
            free(sql.data);
            d->skipped = "macro parameter type or default";
            d->registered = true;
            return OK;
        }
    }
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
    m->macros = d->registered = true;
    return OK;
}

typedef duckdb_v2_replacement_scan_handle scan_handle;
typedef duckdb_v2_replacement_scan_info_handle scan_info;

static DUCKDB_V2_ERROR replacement_scan_create(factory_handle factory, scan_handle *out, error_handle *err) {
    module *m = ib_factory_module(factory);
    if (!m || !out) return ib_duck_error(err, "invalid replacement scan factory or output");
    replacement *r = calloc(1, sizeof(*r));
    if (!r) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate replacement scan");
    r->handle.internal_ptr = r;
    r->owner = m;
    r->next = m->scans;
    m->scans = r;
    *out = &r->handle;
    return OK;
}

static DUCKDB_V2_ERROR replacement_scan_set_callback(scan_handle h, duckdb_v2_replacement_scan_callback_fn callback,
                                                      error_handle *err) {
    replacement *r = h ? h->internal_ptr : NULL;
    if (!r || r->registered) return ib_duck_error(err, "invalid or registered replacement scan");
    r->callback = callback;
    return OK;
}

static DUCKDB_V2_ERROR replacement_scan_set_user_data(scan_handle h, duckdb_v2_opaque *user, error_handle *err) {
    replacement *r = h ? h->internal_ptr : NULL;
    if (!r || r->registered) return ib_duck_error(err, "invalid or registered replacement scan");
    return ib_duck_take_data(&r->user, user, err);
}

static DUCKDB_V2_ERROR extension_register_replacement_scan(module_handle m, scan_handle h, error_handle *err) {
    replacement *r = h ? h->internal_ptr : NULL;
    if (!m || !m->loading || !r || r->owner != m || !r->callback || r->registered)
        return ib_duck_error(err, "invalid replacement scan registration");
    r->registered = true;
    if (m->last_scan) m->last_scan->next_registered = r;
    else m->first_scan = r;
    m->last_scan = r;
    return OK;
}

static void release_scan(replacement *r) {
    duckdb_v2_opaque user = r->user;
    r->user = (duckdb_v2_opaque){0};
    ib_duck_release_data(user);
}

static DUCKDB_V2_ERROR replacement_scan_destroy(scan_handle *handle) {
    if (handle && *handle) {
        replacement *r = (*handle)->internal_ptr;
        *handle = NULL;
        if (!r->registered) release_scan(r);
    }
    return OK;
}

// The host passes one unresolved name or file path and accepts a single
// table-function call. Keep the target separate so it can be changed after
// arguments have been supplied. All callback inputs are borrowed.
typedef struct {
    replacement *scan;
    duckdb_v2_str name;
    char *target;
    ib_writer positional, named;
    idx_t count;
} scan_request;

static DUCKDB_V2_ERROR replacement_scan_get_user_data(scan_info info, void **data, error_handle *err) {
    if (!info || !data) return ib_duck_error(err, "invalid replacement scan user data output");
    *data = ((scan_request *)info->internal_ptr)->scan->user.ptr;
    return OK;
}

static DUCKDB_V2_ERROR replacement_scan_get_name(scan_info info, duckdb_v2_qname_handle *out, error_handle *err) {
    scan_request *q = info ? info->internal_ptr : NULL;
    if (!q) return ib_duck_error(err, "invalid replacement scan");
    return q->scan->owner->api.duckdb_v2_qname_create(&q->name, 1, out, err);
}

static DUCKDB_V2_ERROR replacement_scan_set_function_name(scan_info info, duckdb_v2_qname_handle name,
                                                           error_handle *err) {
    scan_request *q = info ? info->internal_ptr : NULL;
    if (!q || !name) return ib_duck_error(err, "invalid replacement scan function name");
    duckdb_ext_api_v2 *api = &q->scan->owner->api;
    idx_t n;
    DUCKDB_V2_ERROR status = api->duckdb_v2_qname_get_part_count(name, &n, err);
    if (status) return status;
    if (n != 1) return unsupported(err, "qualified replacement function name");
    duckdb_v2_str part;
    status = api->duckdb_v2_qname_get_part(name, 0, &part, err);
    return status ? status : copy_text(&q->target, &part, err);
}

static DUCKDB_V2_ERROR replacement_argument(scan_info info, const duckdb_v2_identifier_t *name,
                                             value_handle value, error_handle *err) {
    scan_request *q = info ? info->internal_ptr : NULL;
    if (!q || !q->target || !value || q->count >= IB_MAX_DYNAMIC_ARGS)
        return ib_duck_error(err, "invalid replacement scan argument or count");
    module *m = q->scan->owner;
    ib_writer *sql = name ? &q->named : &q->positional;
    size_t before = sql->size;
    char *label = NULL;
    if (name) {
        DUCKDB_V2_ERROR status = copy_text(&label, name, err);
        if (status) return status;
    }
    type_handle actual = NULL;
    bool ok = (!before || append(sql, ", ")) && (!label || (identifier(sql, label) && append(sql, " := "))) &&
              !ib_value_type(value, &actual, err);
    free(label);
    logical *type = ib_logical(actual);
    if (ok) ok = !type->count && append(sql, "(") && macro_literal(m, sql, type, value) &&
                 append(sql, ")::") && macro_type(m, sql, type) && sql->size <= (1u << 20);
    ib_release(type);
    if (!ok) {
        sql->size = before;
        return unsupported(err, "unsupported or oversized replacement scan argument");
    }
    ++q->count;
    return OK;
}

static DUCKDB_V2_ERROR replacement_scan_add_argument(scan_info info, value_handle value, error_handle *err) {
    return replacement_argument(info, NULL, value, err);
}

static DUCKDB_V2_ERROR replacement_scan_add_named_argument(scan_info info, const duckdb_v2_identifier_t *name,
                                                            value_handle value, error_handle *err) {
    if (!name) return ib_duck_error(err, "missing replacement scan argument name");
    return replacement_argument(info, name, value, err);
}

static int32_t replace_table(ib_call *call) {
    module *m = call->user;
    ib_string name = *(ib_string *)call->args->data;
    *call->out->valid = 0;
    for (replacement *r = m->first_scan; r; r = r->next_registered) {
        scan_request q = {.scan = r, .name = {name.data, name.size}};
        struct _duckdb_v2_replacement_scan_info info = {&q};
        ib_duck_error_slot slot = {0};
        error_handle err = ib_duck_begin(&slot);
        r->callback(&info, &m->context, &err);
        bool ok = ib_duck_finish(call, &err);
        if (ok && q.target) {
            ib_writer sql = {0};
            ok = identifier(&sql, q.target) && append(&sql, "(") &&
                 ib_write(&sql, q.positional.data, q.positional.size) &&
                 (!q.positional.size || !q.named.size || append(&sql, ", ")) &&
                 ib_write(&sql, q.named.data, q.named.size) && append(&sql, ")") && sql.size <= (1u << 20);
            if (ok) {
                *(ib_string *)call->out->data = (ib_string){(const char *)sql.data, sql.size};
                *call->out->valid = 1;
                call->owner = sql.data;
                call->release = free;
            } else {
                free(sql.data);
                snprintf(call->error, IB_ERROR_SIZE, "cannot emit replacement call within 1 MiB");
            }
        }
        free(q.target);
        free(q.positional.data);
        free(q.named.data);
        if (!ok || *call->out->valid) return ok;
    }
    return 1;
}

static void fill_api(duckdb_ext_api_v2 *api) {
    *api = defaults;
#define INSTALL(name) api->duckdb_v2_##name = name
    INSTALL(context_get_factory);
    INSTALL(table_function_set_filter_pushdown_callback);
    INSTALL(replacement_scan_create);
    INSTALL(replacement_scan_destroy);
    INSTALL(replacement_scan_set_callback);
    INSTALL(replacement_scan_set_user_data);
    INSTALL(replacement_scan_get_user_data);
    INSTALL(replacement_scan_get_name);
    INSTALL(replacement_scan_set_function_name);
    INSTALL(replacement_scan_add_argument);
    INSTALL(replacement_scan_add_named_argument);
    INSTALL(extension_register_replacement_scan);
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
    INSTALL_BUILDERS(pragma);
    INSTALL(pragma_function_set_query_callback);
    INSTALL(pragma_function_query_set_query);
    INSTALL(pragma_function_set_exec_callback);
    INSTALL(cast_function_create);
    INSTALL(cast_function_exec_get_mode);
    INSTALL(cast_function_exec_get_user_data);
    INSTALL(cast_function_exec_get_row_count);
    INSTALL(cast_function_exec_get_input);
    INSTALL(cast_function_exec_get_output);
    INSTALL(cast_function_destroy);
    INSTALL(cast_function_set_source_type);
    INSTALL(cast_function_set_target_type);
    INSTALL(cast_function_set_exec_callback);
    INSTALL(cast_function_set_implicit_cast_cost);
    INSTALL(cast_function_set_user_data);
    INSTALL(extension_register_cast_function);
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
    // The worker releases its catalog before unloading C callbacks.
    ib_factory_detach(m->factory);
    // Destructors can own other function builders. Keep all handles live
    // until the last extension callback and library finalizer have returned.
    for (definition *d = m->definitions; d; d = d->next) {
        if (!d->borrowed) release_user(d);
    }
    for (replacement *r = m->scans; r; r = r->next) release_scan(r);
    ib_duck_copy_release(m->copies);
    ib_duck_config_release(&m->settings);
    if (m->library) dlclose(m->library);
    while (m->scans) {
        replacement *r = m->scans;
        m->scans = r->next;
        free(r);
    }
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
        ib_release(d->kwargs);
        free(d->body);
        free(d->name);
        free(d);
    }
    for (size_t i = 0; i < m->alias_count; ++i) ib_release(m->aliases[i]);
    ib_factory_destroy(m->factory);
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

static bool load(module *m, const char *path, char *error, const ib_factory_services_v1 *services) {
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
#ifdef RTLD_DEEPBIND
    // Embedded C++ methods take precedence over worker ABI exports.
    if (services) mode |= RTLD_DEEPBIND;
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
    m->factory = ib_factory_create(m, services);
    if (!m->factory) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB factory");
        return false;
    }
    m->file_system.internal_ptr = m;
    if (!ib_duck_config_init(&m->settings, &m->context, m->factory, &m->api)) {
        snprintf(error, IB_ERROR_SIZE, "cannot initialize DuckDB configuration");
        return false;
    }
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    duckdb_v2_extension_input input = {get_api, m, &m->context, &err};
    m->settings.reset_to_default = !strcmp(VERSION, "v2.0.0");
    m->loading = true;
    const char *failure = ib_factory_start(m->factory, entry, &input);
    if (failure) ib_duck_error(&err, failure);
    m->loading = m->settings.loading = false;
    if (!ib_duck_finish(&(ib_call){.error = error}, &err)) return false;
    size_t copies = ib_duck_copy_functions(m->copies, &m->context, NULL);
    size_t settings = ib_duck_config_functions(&m->settings, &m->registry, m->name, NULL);
    m->desc.base.count += copies + settings + (m->first_scan != NULL) + m->pragmas;
    bool worker_functions = services && services->registered(services->module);
    for (definition *d = m->definitions; d; d = d->next) {
        if (!d->registered || !d->skipped) continue;
        if (!m->desc.base.count && !m->macros && !worker_functions) {
            snprintf(error, IB_ERROR_SIZE, "unsupported DuckDB signature %.200s: %s", d->name, d->skipped);
            return false;
        }
        fprintf(stderr, "DuckDB partial: %s: %s: unsupported %s\n", m->name, d->name, d->skipped);
    }
    if (m->requested && !m->desc.base.count && (m->macros || worker_functions)) return true;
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
    i -= settings;
    if (settings) ib_duck_config_functions(&m->settings, &m->registry, m->name, m->functions + i);
    if (m->pragmas) {
        static const uint64_t args[] = {IB_VARCHAR, IB_VARCHAR, IB_VARCHAR};
        m->functions[--i] = (ib_function){.name = "pragma", .kind = IB_HOOK, .argc = 3, .args = args,
                                          .result = IB_VARCHAR, .user = m, .scalar = invoke_pragma};
    }
    if (m->first_scan) {
        static const uint64_t arg = IB_VARCHAR;
        m->functions[--i] = (ib_function){.name = m->name, .kind = IB_REPLACEMENT, .argc = 1, .args = &arg,
                                          .result = IB_VARCHAR, .user = m, .scalar = replace_table};
    }
    for (definition *d = m->definitions; d; d = d->next) {
        if (!d->registered || d->skipped || !d->fn.desc.kind || d->fn.desc.kind == PRAGMA_KIND) continue;
        if (d->fn.desc.kind == IB_CAST) {
            m->functions[--i] = d->fn.desc;
            m->functions[i].kind = IB_TRY_CAST;
            m->functions[i].scalar = try_cast;
        }
        m->functions[--i] = d->fn.desc;
    }
    m->desc.base.functions = m->functions;
    return true;
}

// On failure the worker must release objects registered by the package
// before unloading it. Return the partially initialized owner separately.
DUCKDB_EXTENSION_API const ib_extension *iceblood_duckdb_capi_init_v1(
    uint64_t abi, const char *config, char error[IB_ERROR_SIZE], const ib_host *host,
    const ib_factory_services_v1 *services, const ib_extension **failed) {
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
    if (!load(m, config, error, services)) {
        if (failed) *failed = &m->desc.base;
        else close_module(m);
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

DUCKDB_EXTENSION_API const ib_extension *iceblood_extension_init_host_v1(uint64_t abi, const char *config,
                                                                        char error[IB_ERROR_SIZE], const ib_host *host) {
    return iceblood_duckdb_capi_init_v1(abi, config, error, host, NULL, NULL);
}

DUCKDB_EXTENSION_API const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config,
                                                                   char error[IB_ERROR_SIZE]) {
    return iceblood_extension_init_host_v1(abi, config, error, NULL);
}
