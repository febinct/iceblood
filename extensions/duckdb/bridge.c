// The unstable DuckDB 2.0 C API, hosted by an ordinary Iceblood extension.
#include "bridge.h"

#include <ctype.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OK DUCKDB_V2_ERROR_NONE
typedef duckdb_v2_error_info_handle error_handle;
typedef duckdb_v2_logical_type_handle type_handle;
typedef duckdb_v2_factory_handle factory_handle;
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

static DUCKDB_V2_ERROR unsupported(error_handle *err, const char *message) {
    // A private error slot lets the extension handle the failure itself.
    if (!err && active) err = &active;
    return ib_duck_error(err, message);
}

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

// Primitive types carry no parameters. Intern their immutable handles, so a
// signature or vector can return an owned copy without a heap allocation.
typedef struct {
    DUCKDB_V2_LOGICAL_TYPE_ID id;
    const char *name;
    struct _duckdb_v2_logical_type handle;
} primitive;

#define TYPE(i, d) [IB_##i] = {DUCKDB_V2_LOGICAL_TYPE_ID_##d, #d, {&types[IB_##i]}}
static primitive types[] = {
    TYPE(BOOL, BOOLEAN), TYPE(BIGINT, BIGINT), TYPE(DOUBLE, DOUBLE),
    TYPE(VARCHAR, VARCHAR), TYPE(INTEGER, INTEGER), TYPE(UBIGINT, UBIGINT), TYPE(BLOB, BLOB)
};
#undef TYPE
#define N_TYPES (sizeof(types) / sizeof(types[0]))

type_handle ib_duck_type(uint64_t id) {
    return id && id < N_TYPES ? &types[id].handle : NULL;
}

uint64_t ib_duck_type_id(type_handle type) {
    return type ? (uint64_t)((primitive *)type->internal_ptr - types) : 0;
}

static DUCKDB_V2_ERROR factory_create_type_from_id(factory_handle factory, DUCKDB_V2_LOGICAL_TYPE_ID id,
                                                   const duckdb_v2_identifier_t *names,
                                                   const duckdb_v2_value_handle *values, idx_t count,
                                                   type_handle *out, error_handle *err) {
    (void)names;
    (void)values;
    if (!factory || !out) return ib_duck_error(err, "invalid type factory or output");
    if (count) return unsupported(err, "unsupported DuckDB type parameters");
    for (size_t i = 1; i < N_TYPES; ++i) {
        if (types[i].id == id) {
            *out = ib_duck_type(i);
            return OK;
        }
    }
    return unsupported(err, "unsupported DuckDB logical type");
}

static DUCKDB_V2_ERROR factory_create_type_from_text(factory_handle factory, const duckdb_v2_str *text,
                                                     type_handle *out, error_handle *err) {
    if (!factory || !out || !text || !text->ptr) return ib_duck_error(err, "invalid type text or output");
    const char *start = text->ptr;
    size_t len = text->len;
    while (len && isspace((unsigned char)*start)) { ++start; --len; }
    while (len && isspace((unsigned char)start[len - 1])) --len;
    for (size_t i = 1; i < N_TYPES; ++i) {
        if (strlen(types[i].name) == len && !strncasecmp(start, types[i].name, len)) {
            *out = ib_duck_type(i);
            return OK;
        }
    }
    static const struct { const char *name; uint64_t id; } aliases[] = {
        {"bool", IB_BOOL}, {"logical", IB_BOOL},
        {"int", IB_INTEGER}, {"int4", IB_INTEGER}, {"int32", IB_INTEGER},
        {"integral", IB_INTEGER}, {"signed", IB_INTEGER},
        {"int8", IB_BIGINT}, {"int64", IB_BIGINT}, {"long", IB_BIGINT}, {"oid", IB_BIGINT},
        {"uint64", IB_UBIGINT}, {"float8", IB_DOUBLE}, {"double precision", IB_DOUBLE},
        {"text", IB_VARCHAR}, {"string", IB_VARCHAR}, {"char", IB_VARCHAR},
        {"bpchar", IB_VARCHAR}, {"nvarchar", IB_VARCHAR},
        {"binary", IB_BLOB}, {"bytea", IB_BLOB}, {"varbinary", IB_BLOB}
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); ++i) {
        if (strlen(aliases[i].name) == len && !strncasecmp(start, aliases[i].name, len)) {
            *out = ib_duck_type(aliases[i].id);
            return OK;
        }
    }
    return unsupported(err, "unsupported DuckDB logical type");
}

static DUCKDB_V2_ERROR logical_type_copy(type_handle type, type_handle *out, error_handle *err) {
    if (!type || !out) return ib_duck_error(err, "invalid type or output");
    *out = type;
    return OK;
}

static DUCKDB_V2_ERROR logical_type_destroy(type_handle *type) {
    if (type) *type = NULL;
    return OK;
}

static DUCKDB_V2_ERROR logical_type_is_equal(type_handle left, type_handle right, bool *out, error_handle *err) {
    if (!left || !right || !out) return ib_duck_error(err, "invalid type comparison");
    *out = left == right;
    return OK;
}

static DUCKDB_V2_ERROR logical_type_get_id(type_handle type, DUCKDB_V2_LOGICAL_TYPE_ID *id, error_handle *err) {
    if (!type || !id) return ib_duck_error(err, "invalid type or type id");
    *id = types[ib_duck_type_id(type)].id;
    return OK;
}

static DUCKDB_V2_ERROR logical_type_get_name(type_handle type, duckdb_v2_identifier_t *out, error_handle *err) {
    if (!type || !out) return ib_duck_error(err, "invalid type or type name");
    const char *name = types[ib_duck_type_id(type)].name;
    *out = (duckdb_v2_str){name, strlen(name)};
    return OK;
}

static DUCKDB_V2_ERROR logical_type_get_param_count(type_handle type, idx_t *count, error_handle *err) {
    if (!type || !count) return ib_duck_error(err, "invalid type or parameter count");
    *count = 0;
    return OK;
}

static DUCKDB_V2_ERROR logical_type_to_text(type_handle type, char *out, idx_t cap, idx_t *len, error_handle *err) {
    if (!type || !len) return ib_duck_error(err, "invalid type or text length");
    const char *name = types[ib_duck_type_id(type)].name;
    *len = strlen(name);
    if (out && cap <= *len) return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_OBJECT_SIZE, "type name buffer too small");
    if (out) memcpy(out, name, *len + 1);
    return OK;
}

// The module keeps the callbacks alive after the extension destroys its
// builder handles. Freeze registered definitions, including borrowed signatures.
typedef struct definition {
    struct definition *next;
    ib_duck_function fn;
    uint64_t args[IB_MAX_ARGS];
    duckdb_v2_identifier_t parameters[IB_MAX_ARGS];
    size_t positional_only;
    struct _duckdb_v2_scalar_function scalar;
    struct _duckdb_v2_aggregate_function aggregate;
    struct _duckdb_v2_function_signature signature;
    struct _duckdb_v2_function_docs docs;
    char *name;
    bool registered;
} definition;

struct _duckdb_extension_info {
    ib_extension desc;
    void *library;
    char name[256], version[33];
    struct _duckdb_v2_context context;
    struct _duckdb_v2_factory factory;
    duckdb_ext_api_v2 api;
    bool requested, loading;
    definition *definitions;
    ib_function *functions;
};

static DUCKDB_V2_ERROR context_get_factory(duckdb_v2_context_handle ctx, factory_handle *out, error_handle *err) {
    if (!ctx || !out) return ib_duck_error(err, "invalid context or factory output");
    module *m = ctx->internal_ptr;
    *out = &m->factory;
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
    d->fn.desc.kind = kind;
    d->fn.desc.args = d->args;
    d->fn.desc.user = &d->fn;
    d->scalar.internal_ptr = d;
    d->aggregate.internal_ptr = d;
    d->signature.internal_ptr = d;
    d->docs.internal_ptr = d;
    return d;
}

static void release_user(definition *d) {
    if (d->fn.user.destroy) d->fn.user.destroy(d->fn.user.ptr);
    d->fn.user = (duckdb_v2_opaque){0};
}

static DUCKDB_V2_ERROR set_name(definition *d, const duckdb_v2_identifier_t *name, error_handle *err) {
    if (!name || !name->ptr || !name->len || name->len >= SIZE_MAX || memchr(name->ptr, 0, name->len))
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
        if (value == DUCKDB_V2_FUNCTION_PROPERTY_COLLATION_HANDLING_PROPAGATE) return OK;
        break;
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
    if (value || (kind != DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD &&
                  kind != DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY))
        return unsupported(err, "DuckDB functions require fixed positional arguments without defaults");
    if (d->fn.desc.argc == IB_MAX_ARGS) return unsupported(err, "too many DuckDB function parameters");
    module *m = d->fn.context->internal_ptr;
    DUCKDB_V2_ERROR status = m->api.duckdb_v2_validate_utf8(name, err);
    if (status) return status;
    char *copy = NULL;
    if (name->len) {
        copy = malloc(name->len);
        if (!copy) return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot copy parameter name");
        memcpy(copy, name->ptr, name->len);
    }
    // DuckDB groups parameters by kind, preserving declaration order within
    // each group. Standard parameters are callable positionally in Iceblood.
    size_t count = d->fn.desc.argc;
    size_t at = kind == DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY ? d->positional_only++ : count;
    if (at < count) {
        memmove(d->args + at + 1, d->args + at, (count - at) * sizeof(d->args[0]));
        memmove(d->parameters + at + 1, d->parameters + at, (count - at) * sizeof(d->parameters[0]));
    }
    d->parameters[at] = (duckdb_v2_identifier_t){copy, name->len};
    d->args[at] = ib_duck_type_id(type);
    ++d->fn.desc.argc;
    return OK;
}

static DUCKDB_V2_ERROR function_signature_set_return_type(signature_handle sig, type_handle type, error_handle *err) {
    definition *d = sig ? sig->internal_ptr : NULL;
    if (!d || d->registered || !type) return ib_duck_error(err, "invalid DuckDB return type");
    d->fn.desc.result = ib_duck_type_id(type);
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

static bool same_identifier(duckdb_v2_identifier_t a, duckdb_v2_identifier_t b) {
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
    if (!m || !m->loading || d->fn.context != &m->context || !d->name || !d->fn.desc.result)
        return ib_duck_error(err, "incomplete DuckDB function registration");
    for (size_t i = 0; i < d->fn.desc.argc; ++i) {
        for (size_t j = 0; j < i; ++j) {
            if (same_identifier(d->parameters[i], d->parameters[j]))
                return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "duplicate DuckDB parameter name");
        }
    }
    if (d->fn.desc.kind == IB_SCALAR) {
        if (!d->fn.exec) return ib_duck_error(err, "missing DuckDB scalar exec callback");
        d->fn.desc.scalar = ib_duck_scalar;
    } else {
        DUCKDB_V2_ERROR status = ib_duck_aggregate_prepare(&d->fn, err);
        if (status) return status;
    }
    d->registered = true;
    ++m->desc.count;
    return OK;
}

// The two sets of handles have distinct C types even where the operations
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
    static DUCKDB_V2_ERROR kind##_function_set_property(kind##_handle h, DUCKDB_V2_FUNCTION_PROPERTY_KEY key, \
                                                      DUCKDB_V2_FUNCTION_PROPERTY_VALUE value, error_handle *err) { \
        MUTABLE(h); \
        return set_property(d, key, value, err); \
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

#define CALLBACKS(X) \
    X(scalar, exec) \
    X(aggregate, size) \
    X(aggregate, init) \
    X(aggregate, update) \
    X(aggregate, combine) \
    X(aggregate, finalize) \
    X(aggregate, destroy)

#define SET_CALLBACK(kind, phase) \
    static DUCKDB_V2_ERROR kind##_function_set_##phase##_callback( \
        kind##_handle h, duckdb_v2_##kind##_function_##phase##_callback_fn callback, error_handle *err) { \
        MUTABLE(h); \
        d->fn.phase = callback; \
        return OK; \
    }

CALLBACKS(SET_CALLBACK)

static void fill_api(duckdb_ext_api_v2 *api) {
    *api = defaults;
#define INSTALL(name) api->duckdb_v2_##name = name
    INSTALL(context_get_factory);
    INSTALL(library_version);
    INSTALL(error_info_destroy);
    INSTALL(error_info_get_code);
    INSTALL(error_info_set_code);
    INSTALL(error_info_get_text);
    INSTALL(error_info_get_raw_text);
    INSTALL(error_info_set_text);
    INSTALL(factory_create_type_from_id);
    INSTALL(factory_create_type_from_text);
    INSTALL(logical_type_destroy);
    INSTALL(logical_type_copy);
    INSTALL(logical_type_get_id);
    INSTALL(logical_type_get_name);
    INSTALL(logical_type_get_param_count);
    INSTALL(logical_type_is_equal);
    INSTALL(logical_type_to_text);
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
    INSTALL(kind##_function_set_property); \
    INSTALL(kind##_function_set_user_data); \
    INSTALL(extension_register_##kind##_function)
    INSTALL_BUILDERS(scalar);
    INSTALL_BUILDERS(aggregate);
#define INSTALL_CALLBACK(kind, phase) INSTALL(kind##_function_set_##phase##_callback);
    CALLBACKS(INSTALL_CALLBACK)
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
    while (m->definitions) {
        definition *d = m->definitions;
        m->definitions = d->next;
        release_user(d);
        for (size_t i = 0; i < d->fn.desc.argc; ++i) free((void *)d->parameters[i].ptr);
        free(d->name);
        free(d);
    }
    free(m->functions);
    if (m->library) dlclose(m->library);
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
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    duckdb_v2_extension_input input = {get_api, m, &m->context, &err};
    m->loading = true;
    entry(&input);
    m->loading = false;
    if (!ib_duck_finish(&(ib_call){.error = error}, &err)) return false;
    if (!m->requested || !m->desc.count) {
        snprintf(error, IB_ERROR_SIZE, "DuckDB extension registered no scalar or aggregate functions");
        return false;
    }
    m->functions = calloc(m->desc.count, sizeof(*m->functions));
    if (!m->functions) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB extension descriptors");
        return false;
    }
    size_t i = m->desc.count;
    for (definition *d = m->definitions; d; d = d->next) {
        if (d->registered) m->functions[--i] = d->fn.desc;
    }
    m->desc.functions = m->functions;
    return true;
}

DUCKDB_EXTENSION_API const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config,
                                                                   char error[IB_ERROR_SIZE]) {
    if (abi != IB_ABI_V1) {
        snprintf(error, IB_ERROR_SIZE, "unsupported Iceblood extension ABI");
        return NULL;
    }
    module *m = calloc(1, sizeof(*m));
    if (!m) {
        snprintf(error, IB_ERROR_SIZE, "cannot allocate DuckDB extension");
        return NULL;
    }
    m->desc = (ib_extension){.abi = abi, .size = sizeof(ib_extension), .name = m->name,
                             .version = m->version, .user = m, .close = close_module};
    if (!load(m, config, error)) {
        close_module(m);
        return NULL;
    }
    return &m->desc;
}
