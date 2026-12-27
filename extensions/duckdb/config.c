// Each loaded module has one serialized context. SESSION overrides GLOBAL
// within that context. Host policy and execution limits are read-only.
#include "config.h"
#include "callbacks.h"
#include "vectors.h"

#include <errno.h>
#include <limits.h>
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
    value_handle initial, global, session;
    bool supports_global, supports_session, registered, builtin, updating;
    scope default_scope;
    duckdb_v2_opaque user;
    duckdb_v2_custom_option_update_callback_fn update;
} option;

typedef struct {
    option *target;
    scope destination;
    value_handle value;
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
// The config API has no RESET operation. Every callback here comes from SET.
GETTER(custom_option_update_is_reset, update_handle, update, bool, !p->value)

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

static DUCKDB_V2_ERROR cast(option *o, value_handle src, value_handle *out, error_handle *err) {
    ib_duck_config *config = o->config;
    factory_handle factory = config->factory;
    const duckdb_ext_api_v2 *api = config->api;
    duckdb_v2_str text;
    uint64_t kind = ib_logical(o->type)->kind;
    if ((kind == IB_BOOL || kind == IB_BIGINT || kind == IB_INTEGER) && ib_varchar_param(src, &text)) {
        if (kind == IB_BOOL) {
            if (ib_duck_same_identifier(text, TEXT("true")) || ib_duck_same_identifier(text, TEXT("1")))
                return api->duckdb_v2_value_create_bool(factory, true, out, err);
            if (ib_duck_same_identifier(text, TEXT("false")) || ib_duck_same_identifier(text, TEXT("0")))
                return api->duckdb_v2_value_create_bool(factory, false, out, err);
        } else if (text.len && text.len < 64) {
            char buffer[64], *end;
            memcpy(buffer, text.ptr, text.len);
            buffer[text.len] = 0;
            errno = 0;
            long long n = strtoll(buffer, &end, 10);
            if (end == buffer + text.len && !errno) {
                if (kind == IB_BIGINT) return api->duckdb_v2_value_create_bigint(factory, n, out, err);
                if (n >= INT32_MIN && n <= INT32_MAX)
                    return api->duckdb_v2_value_create_int(factory, (int32_t)n, out, err);
            }
        }
        return ib_duck_fail(err, DUCKDB_V2_ERROR_TYPE_CONVERSION, "cannot cast configuration option");
    }
    return api->duckdb_v2_value_cast(factory, src, o->type, out, err);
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

static DUCKDB_V2_ERROR config_set_option_value(config_handle h, const duckdb_v2_str *name, value_handle value,
                                               scope target, error_handle *err) {
    if (!h || !value) return ib_duck_error(err, "invalid config or option value");
    option *o = find(h->internal_ptr, name);
    if (!o) return invalid(err, "unknown configuration option");
    if (target == DEFAULT_SCOPE) target = o->default_scope;
    if (!supports(o, target)) return invalid(err, "unsupported configuration option scope");
    if (o->updating) return invalid(err, "recursive custom option update");
    update u = {o, target, NULL};
    DUCKDB_V2_ERROR code = cast(o, value, &u.value, err);
    if (code) return code;
    if (o->update) {
        struct _duckdb_v2_custom_option_update_info info = {&u};
        ib_duck_error_slot slot = {0};
        error_handle callback = ib_duck_begin(&slot);
        o->updating = true;
        o->update(&info, o->config->context, &callback);
        o->updating = false;
        code = ib_duck_propagate(err, &callback);
        if (code) {
            ib_duck_value_destroy(&u.value);
            return code;
        }
    }
    value_handle *dest = target == GLOBAL ? &o->global : &o->session;
    ib_duck_value_destroy(dest);
    *dest = u.value;
    return OK;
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
