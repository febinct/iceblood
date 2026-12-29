// Each loaded module has one serialized context. SESSION overrides GLOBAL
// within that context. Host policy and execution limits are read-only.
#include "config.h"
#include "callbacks.h"
#include "vectors.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OK DUCKDB_V2_ERROR_NONE
#define GLOBAL DUCKDB_V2_SETTING_SCOPE_GLOBAL
#define SESSION DUCKDB_V2_SETTING_SCOPE_SESSION
#define DEFAULT_SCOPE DUCKDB_V2_SETTING_SCOPE_DEFAULT
#define TEXT(s) (duckdb_v2_str){s, sizeof(s) - 1}
typedef DUCKDB_V2_SETTING_SCOPE scope;
typedef duckdb_v2_config_handle config_handle;
typedef duckdb_v2_option_handle option_handle;
typedef duckdb_v2_custom_option_handle custom_handle;
typedef duckdb_v2_custom_option_update_info_handle update_handle;

typedef struct option {
    struct _duckdb_v2_custom_option handle;
    struct option *next;
    ib_duck_config *config;
    duckdb_v2_str name, description, alias;
    type_handle type;
    uint64_t setting_tag;
    value_handle initial, global, session;
    bool supports_global, supports_session, registered, builtin;
    scope default_scope;
    duckdb_v2_opaque user;
    duckdb_v2_custom_option_update_callback_fn update;
} option;

typedef struct {
    option *target;
    scope destination;
    value_handle value;
    bool reset;
} update;

static DUCKDB_V2_ERROR invalid(error_handle *err, const char *message) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, message);
}

static DUCKDB_V2_ERROR oom(error_handle *err) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_RESOURCE_OUT_OF_MEMORY, "cannot allocate configuration option");
}

static void dispose(option *o) {
    if (!o->builtin) {
        free((void *)o->name.ptr);
        free((void *)o->description.ptr);
    }
    ib_release(ib_logical(o->type));
    ib_duck_value_destroy(&o->initial);
    ib_duck_value_destroy(&o->global);
    ib_duck_value_destroy(&o->session);
    free(o);
}

void ib_duck_config_release(ib_duck_config *config) {
    for (option *o = config->first; o; o = o->next) {
        duckdb_v2_opaque user = o->user;
        o->user = (duckdb_v2_opaque){0};
        o->update = NULL;
        ib_duck_release_data(user);
    }
}

void ib_duck_config_destroy(ib_duck_config *config) {
    while (config->first) {
        option *o = config->first;
        config->first = o->next;
        dispose(o);
    }
}

static void publish(option *o) {
    o->registered = true;
    o->next = o->config->first;
    o->config->first = o;
    ++o->config->count;
}

bool ib_duck_config_init(ib_duck_config *config, duckdb_v2_context_handle context, factory_handle factory,
                         const duckdb_ext_api_v2 *api) {
    *config = (ib_duck_config){.handle = {config}, .context = context, .factory = factory, .api = api, .loading = true};
    static const struct {
        const char *name, *description;
        bool enabled;
    } policies[] = {
        {"enable_external_access", "Trusted extensions can open local files", true},
        {"allow_unsigned_extensions", "The caller verifies the supplied library", true},
        {"allow_community_extensions", "Explicit community libraries are allowed", true},
        {"autoinstall_known_extensions", "Automatically install extensions", false},
        {"autoload_known_extensions", "Automatically load extensions", false},
        {"allow_persistent_secrets", "Use the local persistent secret directory", false},
        {"allow_unredacted_secrets", "Allow displaying unredacted secrets", false},
    };
    for (size_t i = 0; i < sizeof(policies) / sizeof(*policies); ++i) {
        option *o = calloc(1, sizeof(*o));
        if (!o) return false;
        o->config = config;
        o->builtin = true;
        o->name = (duckdb_v2_str){policies[i].name, strlen(policies[i].name)};
        o->description = (duckdb_v2_str){policies[i].description, strlen(policies[i].description)};
        o->default_scope = GLOBAL;
        publish(o);
        if (api->duckdb_v2_value_create_bool(factory, policies[i].enabled, &o->initial, NULL)) return false;
    }
    option *threads = calloc(1, sizeof(*threads));
    if (!threads) return false;
    threads->config = config;
    threads->builtin = true;
    threads->name = TEXT("threads");
    threads->alias = TEXT("worker_threads");
    threads->description = TEXT("Execution threads per extension callback");
    threads->default_scope = GLOBAL;
    publish(threads);
    return !api->duckdb_v2_value_create_bigint(factory, 1, &threads->initial, NULL);
}

static DUCKDB_V2_ERROR context_get_config(duckdb_v2_context_handle ctx, config_handle *out, error_handle *err) {
    ib_duck_config *config = ctx ? ib_duck_settings(ctx->internal_ptr) : NULL;
    if (!config || !out) return ib_duck_error(err, "invalid DuckDB context or config output");
    *out = &config->handle;
    return OK;
}

static option *find(ib_duck_config *config, const duckdb_v2_str *name) {
    if (!config || !name || !name->len || !name->ptr) return NULL;
    for (option *o = config->first; o; o = o->next) {
        if (ib_duck_same_identifier(*name, o->name) || ib_duck_same_identifier(*name, o->alias)) return o;
    }
    return NULL;
}

static DUCKDB_V2_ERROR config_get_option_value(config_handle h, const duckdb_v2_str *name, value_handle *out,
                                               scope *source, error_handle *err) {
    if (!h || !out || !source) return ib_duck_error(err, "invalid DuckDB config or option output");
    *out = NULL;
    option *o = find(h->internal_ptr, name);
    if (!o) return invalid(err, "unknown configuration option");
    *source = o->session ? SESSION : GLOBAL;
    *out = ib_duck_value_copy(o->session ? o->session : o->global ? o->global : o->initial);
    return OK;
}

static DUCKDB_V2_ERROR describe(option *o, option_handle *out, error_handle *err) {
    if (!out) return ib_duck_error(err, "invalid option output");
    *out = NULL;
    if (!o) return invalid(err, "unknown configuration option");
    // Immutable metadata lives until the owning module has been unloaded.
    *out = malloc(sizeof(**out));
    if (!*out) return oom(err);
    (*out)->internal_ptr = o;
    return OK;
}

static DUCKDB_V2_ERROR config_get_option_by_name(config_handle h, const duckdb_v2_str *name, option_handle *out,
                                                 error_handle *err) {
    return describe(find(h ? h->internal_ptr : NULL, name), out, err);
}

static DUCKDB_V2_ERROR config_get_option_count(config_handle h, idx_t *out, error_handle *err) {
    if (!h || !out) return ib_duck_error(err, "invalid config or count output");
    *out = ((ib_duck_config *)h->internal_ptr)->count;
    return OK;
}

static DUCKDB_V2_ERROR config_get_option_by_index(config_handle h, idx_t index, option_handle *out, error_handle *err) {
    ib_duck_config *config = h ? h->internal_ptr : NULL;
    option *o = config ? config->first : NULL;
    while (o && index) {
        o = o->next;
        --index;
    }
    return describe(o, out, err);
}

static DUCKDB_V2_ERROR option_destroy(option_handle *h) {
    if (h) {
        free(*h);
        *h = NULL;
    }
    return OK;
}

#define GETTER(name, handle, data, type, expression) \
    static DUCKDB_V2_ERROR name(handle h, type *out, error_handle *err) { \
        if (!h || !out) return ib_duck_error(err, "invalid " #name " argument"); \
        data *p = h->internal_ptr; \
        *out = (expression); \
        return OK; \
    }

GETTER(option_get_name, option_handle, option, duckdb_v2_str, p->name)
GETTER(option_get_description, option_handle, option, duckdb_v2_str, p->description)
GETTER(option_get_default_value, option_handle, option, value_handle, ib_duck_value_copy(p->initial))
GETTER(option_get_default_scope, option_handle, option, scope, p->default_scope)
GETTER(option_get_alias_count, option_handle, option, idx_t, p->alias.len != 0)
GETTER(custom_option_update_get_user_data, update_handle, update, void *, p->target->user.ptr)
GETTER(custom_option_update_get_value, update_handle, update, value_handle, ib_duck_value_copy(p->value))
GETTER(custom_option_update_get_scope, update_handle, update, scope, p->destination)
GETTER(custom_option_update_is_reset, update_handle, update, bool, p->reset)

static DUCKDB_V2_ERROR option_get_alias(option_handle h, idx_t index, duckdb_v2_str *out, error_handle *err) {
    if (!h || !out) return ib_duck_error(err, "invalid alias output");
    option *o = h->internal_ptr;
    *out = (duckdb_v2_str){0};
    if (index || !o->alias.len) return invalid(err, "option alias index out of range");
    *out = o->alias;
    return OK;
}

static bool supports(option *o, scope target) {
    if (target == GLOBAL) return o->supports_global;
    if (target == SESSION) return o->supports_session;
    return target == DEFAULT_SCOPE && (o->supports_global || o->supports_session);
}

static DUCKDB_V2_ERROR option_supports_scope(option_handle h, scope target, bool *out, error_handle *err) {
    if (!h || !out) return ib_duck_error(err, "invalid scope output");
    *out = supports(h->internal_ptr, target);
    return OK;
}

static DUCKDB_V2_ERROR custom_option_create(factory_handle factory, custom_handle *out, error_handle *err) {
    if (!factory || !out) return ib_duck_error(err, "invalid custom option factory or output");
    *out = NULL;
    option *o = calloc(1, sizeof(*o));
    if (!o) return oom(err);
    o->config = ib_duck_settings(ib_factory_module(factory));
    o->handle.internal_ptr = o;
    o->supports_global = o->supports_session = true;
    *out = &o->handle;
    return OK;
}

static DUCKDB_V2_ERROR custom_option_destroy(custom_handle *h) {
    if (h && *h) {
        option *o = (*h)->internal_ptr;
        *h = NULL;
        if (!o->registered) {
            ib_duck_release_data(o->user);
            dispose(o);
        }
    }
    return OK;
}

#define BUILDER(h) \
    option *o = h ? h->internal_ptr : NULL; \
    if (!o || o->registered) return ib_duck_error(err, "invalid or already registered custom option")

static DUCKDB_V2_ERROR set_string(duckdb_v2_str *target, const duckdb_v2_str *src, error_handle *err) {
    if (!src || src->len >= (1u << 20) || !ib_duck_utf8(src->ptr, src->len) ||
        (src->len && memchr(src->ptr, 0, src->len))) return invalid(err, "invalid custom option text");
    char *text = malloc(src->len + 1);
    if (!text) return oom(err);
    if (src->len) memcpy(text, src->ptr, src->len);
    text[src->len] = 0;
    free((void *)target->ptr);
    *target = (duckdb_v2_str){text, src->len};
    return OK;
}

static DUCKDB_V2_ERROR custom_option_set_name(custom_handle h, const duckdb_v2_str *name, error_handle *err) {
    BUILDER(h);
    return set_string(&o->name, name, err);
}

static DUCKDB_V2_ERROR custom_option_set_description(custom_handle h, const duckdb_v2_str *text, error_handle *err) {
    BUILDER(h);
    return set_string(&o->description, text, err);
}

static DUCKDB_V2_ERROR custom_option_set_type(custom_handle h, type_handle type, error_handle *err) {
    BUILDER(h);
    if (!type) return ib_duck_error(err, "missing custom option type");
    ib_retain(ib_logical(type));
    ib_release(ib_logical(o->type));
    o->type = type;
    return OK;
}

static DUCKDB_V2_ERROR custom_option_set_default_value(custom_handle h, value_handle value, error_handle *err) {
    BUILDER(h);
    if (!value) return ib_duck_error(err, "missing custom option default");
    ib_duck_value_copy(value);
    ib_duck_value_destroy(&o->initial);
    o->initial = value;
    return OK;
}

static DUCKDB_V2_ERROR custom_option_set_default_scope(custom_handle h, scope target, error_handle *err) {
    BUILDER(h);
    if (target != GLOBAL && target != SESSION) return invalid(err, "the scope must be GLOBAL or SESSION");
    o->default_scope = target;
    return OK;
}

static DUCKDB_V2_ERROR custom_option_set_supports_scope(custom_handle h, scope target, bool enabled, error_handle *err) {
    BUILDER(h);
    if (target == GLOBAL) o->supports_global = enabled;
    else if (target == SESSION) o->supports_session = enabled;
    else return invalid(err, "the scope must be GLOBAL or SESSION");
    return OK;
}

static DUCKDB_V2_ERROR custom_option_set_user_data(custom_handle h, duckdb_v2_opaque *user, error_handle *err) {
    BUILDER(h);
    return ib_duck_take_data(&o->user, user, err);
}

static DUCKDB_V2_ERROR custom_option_set_update_callback(custom_handle h, duckdb_v2_custom_option_update_callback_fn fn,
                                                         error_handle *err) {
    BUILDER(h);
    o->update = fn;
    return OK;
}

static bool unsigned_kind(uint64_t kind) {
    return kind == IB_UBIGINT || (kind >= IB_UTINYINT && kind <= IB_UINTEGER);
}

static bool numeric_kind(uint64_t kind) {
    return unsigned_kind(kind) || kind == IB_BIGINT || kind == IB_INTEGER || kind == IB_SMALLINT ||
           kind == IB_TINYINT || kind == IB_FLOAT || kind == IB_DOUBLE;
}

static DUCKDB_V2_ERROR bad_cast(error_handle *err) {
    return ib_duck_fail(err, DUCKDB_V2_ERROR_TYPE_CONVERSION, "cannot cast configuration option");
}

#include "config_list.h"

static DUCKDB_V2_ERROR cast(option *o, value_handle src, value_handle *out, error_handle *err) {
    ib_duck_config *config = o->config;
    factory_handle factory = config->factory;
    const duckdb_ext_api_v2 *api = config->api;
    duckdb_v2_str text;
    uint64_t kind = ib_logical(o->type)->kind;
    if (varchar_list(ib_logical(o->type)) && ib_varchar_param(src, &text))
        return cast_list(ib_logical(o->type), text, out, err);
    if ((kind != IB_BOOL && !numeric_kind(kind)) || !ib_varchar_param(src, &text))
        return api->duckdb_v2_value_cast(factory, src, o->type, out, err);
    if (kind == IB_BOOL) {
        if (ib_duck_same_identifier(text, TEXT("true")) || ib_duck_same_identifier(text, TEXT("1")) ||
            ib_duck_same_identifier(text, TEXT("yes")) || ib_duck_same_identifier(text, TEXT("t")) ||
            ib_duck_same_identifier(text, TEXT("y")))
            return api->duckdb_v2_value_create_bool(factory, true, out, err);
        if (ib_duck_same_identifier(text, TEXT("false")) || ib_duck_same_identifier(text, TEXT("0")) ||
            ib_duck_same_identifier(text, TEXT("no")) || ib_duck_same_identifier(text, TEXT("f")) ||
            ib_duck_same_identifier(text, TEXT("n")))
            return api->duckdb_v2_value_create_bool(factory, false, out, err);
        return bad_cast(err);
    }
    char buffer[128], *end;
    if (!text.len || text.len >= sizeof(buffer)) return bad_cast(err);
    memcpy(buffer, text.ptr, text.len);
    buffer[text.len] = 0;
    errno = 0;
    if (kind == IB_FLOAT) {
        float n = strtof(buffer, &end);
        if (end != buffer + text.len || errno) return bad_cast(err);
        return api->duckdb_v2_value_create_float(factory, n, out, err);
    }
    if (kind == IB_DOUBLE) {
        double n = strtod(buffer, &end);
        if (end != buffer + text.len || errno) return bad_cast(err);
        return api->duckdb_v2_value_create_double(factory, n, out, err);
    }
    // Parse at full width. The value API range-checks narrowing casts.
    value_handle number = NULL;
    DUCKDB_V2_ERROR code;
    if (unsigned_kind(kind)) {
        if (memchr(buffer, '-', text.len)) return bad_cast(err);
        uint64_t n = strtoull(buffer, &end, 10);
        if (end != buffer + text.len || errno) return bad_cast(err);
        code = api->duckdb_v2_value_create_ubigint(factory, n, &number, err);
    } else {
        int64_t n = strtoll(buffer, &end, 10);
        if (end != buffer + text.len || errno) return bad_cast(err);
        code = api->duckdb_v2_value_create_bigint(factory, n, &number, err);
    }
    if (!code) code = api->duckdb_v2_value_cast(factory, number, o->type, out, err);
    ib_duck_value_destroy(&number);
    return code;
}

static DUCKDB_V2_ERROR extension_register_custom_option(duckdb_v2_extension_handle extension, custom_handle h,
                                                        error_handle *err) {
    BUILDER(h);
    ib_duck_config *config = ib_duck_settings(extension);
    if (!config || !config->loading || o->config != config) return invalid(err, "invalid option registration target");
    if (!o->name.len || find(config, &o->name)) return invalid(err, "missing or duplicate custom option name");
    scope target = o->default_scope;
    if (target == DEFAULT_SCOPE) target = o->supports_session ? SESSION : GLOBAL;
    if (!supports(o, target)) return invalid(err, "unsupported custom option default scope");
    if (!o->type && o->initial) {
        DUCKDB_V2_ERROR code = ib_value_type(o->initial, &o->type, err);
        if (code) return code;
    }
    if (!o->type || !ib_logical(o->type)->kind || ib_logical(o->type)->kind == IB_ANY)
        return invalid(err, "custom option requires a concrete type");
    value_handle value = NULL;
    DUCKDB_V2_ERROR code = o->initial ? cast(o, o->initial, &value, err)
        : config->api->duckdb_v2_value_create_null(config->factory, o->type, &value, err);
    if (code) return code;
    ib_duck_value_destroy(&o->initial);
    o->initial = value;
    o->default_scope = target;
    publish(o);
    return OK;
}

static DUCKDB_V2_ERROR custom_option_update_set_value(update_handle h, value_handle value, error_handle *err) {
    if (!h || !value) return ib_duck_error(err, "invalid custom option update");
    update *u = h->internal_ptr;
    value_handle replacement = NULL;
    DUCKDB_V2_ERROR code = cast(u->target, value, &replacement, err);
    if (code) return code;
    ib_duck_value_destroy(&u->value);
    u->value = replacement;
    return OK;
}

// A NULL handle denotes RESET. SET NULL carries a typed value handle.
// The callback sees the declared default on RESET. Version 2.0.0 writes
// that default into the session slot. Version 2.0.1 clears the override.
static DUCKDB_V2_ERROR prepare_update(option *o, scope target, value_handle value, value_handle *out, error_handle *err) {
    if (!supports(o, target)) return invalid(err, "unsupported configuration option scope");
    if (o->config->updating) return invalid(err, "recursive custom option update");
    update u = {o, target, NULL, !value};
    DUCKDB_V2_ERROR code = OK;
    if (value) code = cast(o, value, &u.value, err);
    else u.value = ib_duck_value_copy(o->initial);
    if (code) return code;
    if (o->update) {
        struct _duckdb_v2_custom_option_update_info info = {&u};
        ib_duck_error_slot slot = {0};
        error_handle callback = ib_duck_begin(&slot);
        o->config->updating = true;
        o->update(&info, o->config->context, &callback);
        o->config->updating = false;
        code = ib_duck_propagate(err, &callback);
    }
    if (code || u.reset) ib_duck_value_destroy(&u.value);
    if (!code && u.reset && target == SESSION && o->config->reset_to_default)
        u.value = ib_duck_value_copy(o->initial);
    *out = u.value;
    return code;
}

static void commit_update(option *o, scope target, value_handle value) {
    value_handle *dest = target == GLOBAL ? &o->global : &o->session;
    ib_duck_value_destroy(dest);
    *dest = value;
}

static DUCKDB_V2_ERROR config_set_option_value(config_handle h, const duckdb_v2_str *name, value_handle value,
                                               scope target, error_handle *err) {
    if (!h || !value) return ib_duck_error(err, "invalid config or option value");
    option *o = find(h->internal_ptr, name);
    if (!o) return invalid(err, "unknown configuration option");
    if (target == DEFAULT_SCOPE) target = o->default_scope;
    value_handle replacement = NULL;
    DUCKDB_V2_ERROR code = prepare_update(o, target, value, &replacement, err);
    if (!code) commit_update(o, target, replacement);
    return code;
}

static DUCKDB_V2_ERROR config_set_option_text(config_handle h, const duckdb_v2_str *name, const duckdb_v2_str *text,
                                              scope target, error_handle *err) {
    ib_duck_config *config = h ? h->internal_ptr : NULL;
    if (!config) return ib_duck_error(err, "invalid config");
    value_handle value = NULL;
    DUCKDB_V2_ERROR code = config->api->duckdb_v2_value_create_varchar(config->factory, text, &value, err);
    if (!code) code = config_set_option_value(h, name, value, target, err);
    ib_duck_value_destroy(&value);
    return code;
}

// Encode the candidate before publishing either slot. A GLOBAL update
// shadowed by a SESSION value must still return the session value.
static DUCKDB_V2_ERROR encode_setting(ib_call *call, option *o, value_handle local, value_handle global,
                                      error_handle *err) {
    value_handle effective = local ? local : global ? global : o->initial;
    logical *type = ib_logical(o->type);
    uint8_t valid = 0;
    union { ib_string text; int64_t i; uint64_t u; double d; } slot = {0};
    ib_vector out = {type->kind, &slot, &valid};
    if (!ib_duck_value_get(effective, type, &out)) return invalid(err, "invalid configuration value");
    if (valid && varchar_list(type)) {
        ib_writer reply = {0};
        if (!list_reply(&reply, slot.text, local != NULL)) {
            free(reply.data);
            return invalid(err, "invalid or oversized VARCHAR[] setting");
        }
        *call->out->valid = 1;
        *(ib_string *)call->out->data = (ib_string){(const char *)reply.data, reply.size};
        call->owner = reply.data;
        call->release = free;
        return OK;
    }
    ib_string text = {0};
    char digits[64];
    if (valid && type->kind == IB_VARCHAR) {
        text = slot.text;
        if (text.size > (8u << 20) || !ib_duck_utf8(text.data, text.size))
            return invalid(err, "invalid or oversized extension setting");
    } else if (valid) {
        int n;
        if (type->kind == IB_BOOL) n = snprintf(digits, sizeof(digits), "%s", slot.i ? "true" : "false");
        else if (type->kind == IB_FLOAT) n = snprintf(digits, sizeof(digits), "%.9g", slot.d);
        else if (type->kind == IB_DOUBLE) n = snprintf(digits, sizeof(digits), "%.17g", slot.d);
        else if (unsigned_kind(type->kind)) n = snprintf(digits, sizeof(digits), "%" PRIu64, slot.u);
        else n = snprintf(digits, sizeof(digits), "%" PRId64, slot.i);
        if (n < 0 || (size_t)n >= sizeof(digits)) return invalid(err, "cannot encode configuration value");
        text = (ib_string){digits, (size_t)n};
    }
    char *reply = malloc(3 + text.size);
    if (!reply) return oom(err);
    reply[0] = local || global || valid ? (char)type->kind : 0;
    reply[1] = valid;
    reply[2] = local != NULL;
    if (text.size) memcpy(reply + 3, text.data, text.size);
    *call->out->valid = 1;
    *(ib_string *)call->out->data = (ib_string){reply, 3 + text.size};
    call->owner = reply;
    call->release = free;
    return OK;
}

static DUCKDB_V2_ERROR setting_call(ib_call *call, error_handle *err) {
    option *o = call->user;
    if (!o || call->count != 1 || call->argc != 2 || !call->args || !call->out ||
        call->args[0].type != IB_BIGINT || call->args[1].type != IB_VARCHAR ||
        !call->args[0].valid || !*call->args[0].valid || !call->args[0].data || !call->args[1].valid ||
        call->out->type != IB_VARCHAR || !call->out->valid || !call->out->data)
        return invalid(err, "invalid extension setting call");
    uint64_t op;
    memcpy(&op, call->args[0].data, sizeof(op));
    bool supplied = *call->args[1].valid;
    if (op == 12 && !supplied) {
        *call->out->valid = 1;
        *(ib_string *)call->out->data = (ib_string){o->description.ptr ? o->description.ptr : "", o->description.len};
        return OK;
    }
    uint64_t action = op & ~UINT64_C(3), level = op & 3;
    if ((op && ((action != 4 && action != 8) || level == 3)) || (action != 4 && supplied))
        return invalid(err, "invalid extension setting operation");
    if (!op) return encode_setting(call, o, o->session, o->global, err);
    scope target = level == 1 ? SESSION : level == 2 ? GLOBAL : o->default_scope;
    value_handle input = NULL, replacement = NULL;
    DUCKDB_V2_ERROR code = OK;
    if (action == 4) {
        if (supplied) {
            if (!call->args[1].data) return invalid(err, "missing configuration value");
            ib_string raw = *(const ib_string *)call->args[1].data;
            if (raw.size > (8u << 20)) return invalid(err, "extension setting exceeds 8 MiB");
            duckdb_v2_str text = {raw.data, raw.size};
            code = o->config->api->duckdb_v2_value_create_varchar(o->config->factory, &text, &input, err);
        } else code = o->config->api->duckdb_v2_value_create_null(o->config->factory, o->type, &input, err);
    }
    if (!code) code = prepare_update(o, target, input, &replacement, err);
    ib_duck_value_destroy(&input);
    if (code) return code;
    code = encode_setting(call, o, target == SESSION ? replacement : o->session,
                          target == GLOBAL ? replacement : o->global, err);
    if (code) ib_duck_value_destroy(&replacement);
    else commit_update(o, target, replacement);
    return code;
}

static int32_t setting(ib_call *call) {
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    DUCKDB_V2_ERROR code = setting_call(call, &err);
    if (code && !slot.code) ib_duck_fail(&err, code, "extension setting failed");
    return ib_duck_finish(call, &err);
}

idx_t ib_duck_config_functions(ib_duck_config *config, ib_registry *registry, const char *module, ib_function *out) {
    static const uint64_t args[] = {IB_BIGINT, IB_VARCHAR};
    idx_t count = 0;
    for (option *o = config->first; o; o = o->next) {
        // Policies and limits belong to the host. Never republish their
        // internal read-only mirrors as extension-owned SQL options.
        if (o->builtin) continue;
        if (!out) {
            logical *type = ib_logical(o->type);
            if (o->name.len <= 4095 - strlen(module) - 1) {
                if (varchar_list(type)) o->setting_tag = ib_duck_type_id(registry, o->type);
                else if (type->kind == IB_BOOL || type->kind == IB_VARCHAR || numeric_kind(type->kind))
                    o->setting_tag = type->kind;
            }
            if (!o->setting_tag)
                fprintf(stderr, "DuckDB partial: %s: %.200s: unsupported custom option name or type\n",
                        module, o->name.ptr);
        }
        if (!o->setting_tag) continue;
        uint64_t flags = (o->setting_tag << 16) | (o->default_scope == GLOBAL ? IB_SETTING_GLOBAL : 0);
        if (out) out[count] = (ib_function){.name = o->name.ptr, .kind = IB_SETTING, .argc = 2, .args = args,
                                            .result = IB_VARCHAR, .flags = flags, .user = o, .scalar = setting};
        ++count;
    }
    return count;
}

void ib_duck_config_api(duckdb_ext_api_v2 *api) {
#define INSTALL(name) api->duckdb_v2_##name = name
    INSTALL(context_get_config);
    INSTALL(config_get_option_value);
    INSTALL(config_get_option_by_name);
    INSTALL(config_get_option_by_index);
    INSTALL(config_get_option_count);
    INSTALL(config_set_option_value);
    INSTALL(config_set_option_text);
    INSTALL(option_destroy);
    INSTALL(option_get_name);
    INSTALL(option_get_description);
    INSTALL(option_get_default_value);
    INSTALL(option_get_default_scope);
    INSTALL(option_get_alias);
    INSTALL(option_get_alias_count);
    INSTALL(option_supports_scope);
    INSTALL(custom_option_create);
    INSTALL(custom_option_destroy);
    INSTALL(custom_option_set_name);
    INSTALL(custom_option_set_description);
    INSTALL(custom_option_set_type);
    INSTALL(custom_option_set_default_value);
    INSTALL(custom_option_set_default_scope);
    INSTALL(custom_option_set_supports_scope);
    INSTALL(custom_option_set_user_data);
    INSTALL(custom_option_set_update_callback);
    INSTALL(custom_option_update_get_user_data);
    INSTALL(custom_option_update_get_value);
    INSTALL(custom_option_update_set_value);
    INSTALL(custom_option_update_get_scope);
    INSTALL(custom_option_update_is_reset);
    INSTALL(extension_register_custom_option);
}
