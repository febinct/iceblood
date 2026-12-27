#define _POSIX_C_SOURCE 200809L
#include "query.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct config_option {
    struct _duckdb_config_option handle;
    struct config_option *next;
    ib_duck_config *config;
    char *name, *description;
    duckdb_logical_type type;
    duckdb_value initial, session, global;
    duckdb_config_option_scope scope;
    uint64_t tag;
} option;

static void release(option *o) {
    free(o->name);
    free(o->description);
    ib_duck_destroy_type(&o->type);
    ib_duck_destroy_value(&o->initial);
    ib_duck_destroy_value(&o->session);
    ib_duck_destroy_value(&o->global);
    free(o);
}

void ib_duck_config_close(ib_duck_config *config) {
    while (config->first) {
        option *o = config->first;
        config->first = o->next;
        release(o);
    }
}

static duckdb_config_option create_config_option(void) {
    ib_duck_config *config = ib_duck_loading_config(NULL);
    option *o = config ? calloc(1, sizeof(*o)) : NULL;
    if (!o) {
        ib_duck_error("could not allocate DuckDB configuration option");
        return NULL;
    }
    o->config = config;
    o->next = config->first;
    config->first = o;
    o->scope = DUCKDB_CONFIG_OPTION_SCOPE_SESSION;
    return &o->handle;
}

static void destroy_config_option(duckdb_config_option *handle) {
    if (!handle || !*handle) return;
    option *o = (option *)*handle;
    *handle = NULL;
    option **link = &o->config->first;
    while (*link != o) link = &(*link)->next;
    *link = o->next;
    release(o);
}

static void assign(char **field, const char *text) {
    if (!text || !ib_duck_utf8(text, strlen(text))) {
        ib_duck_error("invalid DuckDB option text");
        return;
    }
    char *copy = strdup(text);
    if (!copy) ib_duck_error("out of memory copying DuckDB option");
    free(*field);
    *field = copy;
}

static void config_option_set_name(duckdb_config_option handle, const char *name) {
    if (handle) assign(&((option *)handle)->name, name);
}

static void config_option_set_description(duckdb_config_option handle, const char *text) {
    if (handle) assign(&((option *)handle)->description, text);
}

static void config_option_set_default_scope(duckdb_config_option handle, duckdb_config_option_scope scope) {
    if (handle) ((option *)handle)->scope = scope;
}

static void config_option_set_type(duckdb_config_option handle, duckdb_logical_type type) {
    if (!handle || !type) return;
    option *o = (option *)handle;
    duckdb_logical_type copy = ib_duck_clone_type(type);
    ib_duck_destroy_type(&o->type);
    o->type = copy;
}

static void config_option_set_default_value(duckdb_config_option handle, duckdb_value value) {
    if (!handle || !value) return;
    option *o = (option *)handle;
    duckdb_value copy = ib_duck_clone_value(value);
    ib_duck_destroy_value(&o->initial);
    o->initial = copy;
}

// These describe the same local execution policy as the v2 adapter.
static const struct {
    const char *name;
    bool enabled;
} policies[] = {
    {"enable_external_access", true}, {"allow_unsigned_extensions", true},
    {"allow_community_extensions", true}, {"autoinstall_known_extensions", false},
    {"autoload_known_extensions", false}, {"allow_unredacted_secrets", false},
};

static option *find(ib_duck_config *config, const char *name) {
    for (option *o = config->first; o; o = o->next)
        if (o->tag && !strcasecmp(o->name, name)) return o;
    return NULL;
}

static duckdb_value builtin(ib_duck_config *config, const char *name) {
    for (size_t i = 0; i < sizeof(policies) / sizeof(*policies); ++i)
        if (!strcasecmp(name, policies[i].name)) return config->api->duckdb_create_bool(policies[i].enabled);
    if (!strcasecmp(name, "threads") || !strcasecmp(name, "worker_threads"))
        return config->api->duckdb_create_int64(1);
    return NULL;
}

static duckdb_state register_config_option(duckdb_connection con, duckdb_config_option handle) {
    option *o = (option *)handle;
    if (!con || !o || ib_duck_loading_config(con) != o->config || !o->name || !*o->name ||
        strlen(o->name) > 4095 || find(o->config, o->name) ||
        (o->scope != DUCKDB_CONFIG_OPTION_SCOPE_SESSION && o->scope != DUCKDB_CONFIG_OPTION_SCOPE_GLOBAL))
        return DuckDBError;
    duckdb_value existing = builtin(o->config, o->name);
    if (existing) {
        ib_duck_destroy_value(&existing);
        return DuckDBError;
    }
    duckdb_logical_type type = o->type ? o->type : ib_duck_value_type(o->initial);
    uint64_t tag = ib_duck_exact_tag(NULL, type);
    if (!tag || tag > IB_FLOAT || tag == IB_BLOB) return DuckDBError;
    // The builder can be destroyed or reused immediately after registration.
    option *copy = (option *)create_config_option();
    if (!copy) return DuckDBError;
    assign(&copy->name, o->name);
    assign(&copy->description, o->description ? o->description : "");
    copy->type = ib_duck_clone_type(type);
    if (o->initial) copy->initial = ib_duck_cast_value(o->initial, type);
    if (!copy->name || !copy->description || !copy->type || (o->initial && !copy->initial)) return DuckDBError;
    copy->tag = tag;
    copy->scope = o->scope;
    ++o->config->count;
    return DuckDBSuccess;
}

static duckdb_value client_context_get_config_option(duckdb_client_context ctx, const char *name,
                                                      duckdb_config_option_scope *scope) {
    ib_duck_config *config = ib_duck_context_config(ctx);
    if (scope) *scope = DUCKDB_CONFIG_OPTION_SCOPE_INVALID;
    if (!config || !name) return NULL;
    option *o = find(config, name);
    if (!o) {
        duckdb_value value = builtin(config, name);
        if (value && scope) *scope = DUCKDB_CONFIG_OPTION_SCOPE_GLOBAL;
        return value;
    }
    duckdb_value value = o->session ? o->session : o->global ? o->global : o->initial;
    if (!value || (!o->session && !o->global && ib_duck_is_null(value))) return NULL;
    if (scope) *scope = o->session ? DUCKDB_CONFIG_OPTION_SCOPE_SESSION : DUCKDB_CONFIG_OPTION_SCOPE_GLOBAL;
    return ib_duck_clone_value(value);
}

static void invoke(ib_call *call) {
    option *o = call->user;
    if (call->count != 1 || call->argc != 2 || !call->args || !call->out ||
        call->args[0].type != IB_BIGINT || call->args[1].type != IB_VARCHAR ||
        !*call->args[0].valid || call->out->type != IB_VARCHAR) {
        ib_duck_error("invalid DuckDB setting call");
        return;
    }
    uint64_t op = *(const uint64_t *)call->args[0].data;
    bool provided = *call->args[1].valid;
    if (op == 12 && !provided) {
        *call->out->valid = 1;
        *(ib_string *)call->out->data = (ib_string){o->description, strlen(o->description)};
        return;
    }
    uint64_t action = op & ~UINT64_C(3), scope = op & 3;
    if ((op && ((action != 4 && action != 8) || scope == 3)) || (action != 4 && provided)) {
        ib_duck_error("invalid DuckDB setting operation");
        return;
    }
    bool session = scope ? scope == 1 : o->scope == DUCKDB_CONFIG_OPTION_SCOPE_SESSION;
    duckdb_value target = NULL;
    if (action == 4) {
        duckdb_value input = ib_duck_value(NULL, &call->args[1], DUCKDB_TYPE_VARCHAR);
        target = ib_duck_cast_value(input, o->type);
        ib_duck_destroy_value(&input);
        if (!target) {
            ib_duck_error("invalid value for DuckDB setting");
            return;
        }
    }
    // Encode the effective value before committing either slot.
    duckdb_value local = action && session ? target : o->session;
    duckdb_value global = action && !session ? target : o->global;
    duckdb_value effective = local ? local : global ? global : o->initial;
    bool valid = effective && !ib_duck_is_null(effective);
    char *text = valid ? o->config->api->duckdb_get_varchar(effective) : NULL;
    size_t n = !text ? 0 : o->tag == IB_VARCHAR ? ib_duck_parameter(effective).slot.bytes.size : strlen(text);
    char *reply = n <= (8u << 20) && (!valid || text) ? malloc(3 + n) : NULL;
    if (!reply) {
        ib_duck_error("cannot encode DuckDB setting");
        ib_duck_destroy_value(&target);
        free(text);
        return;
    }
    reply[0] = local || global || valid ? (char)o->tag : 0;
    reply[1] = valid;
    reply[2] = local != NULL;
    if (n) memcpy(reply + 3, text, n);
    free(text);
    if (action) {
        duckdb_value *slot = session ? &o->session : &o->global;
        ib_duck_destroy_value(slot);
        *slot = target;
    }
    *call->out->valid = 1;
    *(ib_string *)call->out->data = (ib_string){reply, 3 + n};
    call->owner = reply;
    call->release = free;
}

static int32_t setting(ib_call *call) {
    ib_duck_scope previous = ib_duck_enter(call->error, ((option *)call->user)->config);
    invoke(call);
    return ib_duck_leave(previous);
}

void ib_duck_config_functions(ib_duck_config *config, ib_function *out) {
    static const uint64_t args[] = {IB_BIGINT, IB_VARCHAR};
    for (option *o = config->first; o; o = o->next) {
        if (!o->tag) continue;
        uint64_t flags = o->tag << 16;
        if (o->scope == DUCKDB_CONFIG_OPTION_SCOPE_GLOBAL) flags |= IB_SETTING_GLOBAL;
        *out++ = (ib_function){.name = o->name, .kind = IB_SETTING, .argc = 2, .args = args,
                              .result = IB_VARCHAR, .flags = flags, .user = o, .scalar = setting};
    }
}

void ib_duck_config_api(duckdb_ext_api_v1 *api) {
#define INSTALL(name) api->duckdb_##name = name
    INSTALL(create_config_option);
    INSTALL(destroy_config_option);
    INSTALL(config_option_set_name);
    INSTALL(config_option_set_description);
    INSTALL(config_option_set_type);
    INSTALL(config_option_set_default_scope);
    INSTALL(config_option_set_default_value);
    INSTALL(register_config_option);
    INSTALL(client_context_get_config_option);
#undef INSTALL
}
