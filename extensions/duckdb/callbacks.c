// DuckDB v2 shares one bind input API across scalar, aggregate and table functions.
#include "callbacks.h"
#include "vectors.h"
#include "config.h"

#include <stdio.h>
#include <stdlib.h>

#define OK DUCKDB_V2_ERROR_NONE
typedef duckdb_v2_function_bind_info_handle bind_handle;

void ib_duck_release_data(duckdb_v2_opaque data) {
    if (data.destroy) data.destroy(data.ptr);
}

DUCKDB_V2_ERROR ib_duck_take_data(duckdb_v2_opaque *dest, duckdb_v2_opaque *src, error_handle *err) {
    if (!dest || !src) return ib_duck_error(err, "invalid DuckDB state");
    ib_duck_release_data(*dest);
    *dest = *src;
    *src = (duckdb_v2_opaque){0};
    return OK;
}

static DUCKDB_V2_ERROR function_bind_set_bind_data(bind_handle info, duckdb_v2_opaque *data, error_handle *err) {
    ib_duck_bind_input *in = info ? info->internal_ptr : NULL;
    if (in && !in->bind)
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "use duckdb_v2_scalar_function_bind_set_bind_data");
    return ib_duck_take_data(in ? in->bind : NULL, data, err);
}

static DUCKDB_V2_ERROR function_bind_get_user_data(bind_handle info, void **data, error_handle *err) {
    ib_duck_bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !data) return ib_duck_error(err, "invalid DuckDB bind handle or user data output");
    *data = in->fn->user.ptr;
    return OK;
}

ib_duck_function *ib_duck_signature(ib_duck_invocation *inv, ib_duck_function *decl, ib_call *call) {
    bool variadic = decl->desc.flags & IB_VARIADIC;
    if (!(decl->desc.flags & (IB_VARIADIC | IB_PARAMETERS | IB_DYNAMIC_SCHEMA))) return decl;
    idx_t fixed = decl->desc.argc - variadic;
    if (call->argc < fixed || (!variadic && call->argc != fixed) || call->argc > IB_MAX_ARGS) {
        snprintf(call->error, IB_ERROR_SIZE, "invalid DuckDB argument count");
        return NULL;
    }
    ib_duck_function *fn = &inv->fn;
    *fn = *decl;
    fn->present = (decl->desc.flags & IB_PARAMETERS) ? ((const ib_call_with_types *)call)->present :
                  decl->desc.kind == IB_TABLE ? *(const uint64_t *)call->other : UINT64_MAX;
    fn->desc.argc = call->argc - !!decl->kwargs;
    fn->variadic = call->argc - fixed;
    fn->desc.args = inv->tags;
    fn->parameters = inv->names;
    fn->defaults = inv->defaults;
    fn->null_defaults = 0;
    for (idx_t i = 0; i < call->argc; ++i) {
        idx_t slot = i;
        if (variadic && i >= decl->positional)
            slot = i < decl->positional + fn->variadic ? decl->positional : i - fn->variadic + 1;
        inv->tags[i] = decl->desc.args[slot];
        inv->names[i] = decl->parameters[slot];
        inv->defaults[i] = decl->defaults[slot];
        fn->arguments[i] = decl->arguments[slot];
        fn->default_tags[i] = decl->default_tags[slot];
        if ((decl->null_defaults >> slot) & 1) fn->null_defaults |= UINT64_C(1) << i;
        if (i < fn->desc.argc && !((fn->present >> i) & 1) && !inv->defaults[i]) {
            snprintf(call->error, IB_ERROR_SIZE, "missing required DuckDB argument %.200s", inv->names[i].ptr);
            return NULL;
        }
    }
    if (decl->kwargs && ((fn->present >> fn->desc.argc) & 1)) {
        ib_registry view;
        const ib_registry *types = ib_input_types(fn, call, &view);
        if (!types) return NULL;
        const ib_nested_type *keywords = ib_registry_get(types, call->args[fn->desc.argc].type);
        if (!keywords || keywords->kind != IB_STRUCT) {
            snprintf(call->error, IB_ERROR_SIZE, "expected a struct of DuckDB keyword arguments");
            return NULL;
        }
        fn->keywords = *keywords;
        if (fn->kwargs->kind != IB_ANY) {
            for (idx_t i = 0; i < keywords->count; ++i) {
                logical *t = ib_logical(ib_duck_type(types, keywords->fields[i].type));
                bool match = ib_same_type(t, fn->kwargs);
                ib_release(t);
                if (!match) {
                    snprintf(call->error, IB_ERROR_SIZE, "DuckDB keyword argument %.200s has the wrong type",
                             keywords->fields[i].name);
                    return NULL;
                }
            }
        }
    }
    return fn;
}

static duckdb_v2_identifier_t argument_name(ib_duck_function *fn, idx_t i) {
    if (fn->desc.kind == PRAGMA_KIND || i < fn->desc.argc) return fn->parameters[i];
    const char *name = fn->keywords.fields[i - fn->desc.argc].name;
    return (duckdb_v2_identifier_t){name, strlen(name)};
}

static DUCKDB_V2_ERROR function_bind_get_arg_count(bind_handle info, idx_t *fixed, idx_t *variadic,
                                                   idx_t *named, idx_t *kwargs, error_handle *err) {
    ib_duck_bind_input *in = info ? info->internal_ptr : NULL;
    if (!in) return ib_duck_error(err, "invalid DuckDB bind handle");
    if (fixed) *fixed = in->positional;
    if (named) *named = in->fn->desc.argc - in->positional - in->fn->variadic;
    if (variadic) *variadic = in->fn->variadic;
    if (kwargs) *kwargs = in->fn->keywords.count;
    return OK;
}

static DUCKDB_V2_ERROR function_bind_get_arg_index(bind_handle info, const duckdb_v2_identifier_t *name,
                                                   idx_t *index, bool *found, error_handle *err) {
    ib_duck_bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !name || !index || !found || !ib_duck_utf8(name->ptr, name->len))
        return ib_duck_error(err, "invalid DuckDB parameter lookup");
    *found = false;
    for (idx_t i = in->fn->positional_only; i < in->fn->desc.argc + in->fn->keywords.count; ++i) {
        if (name->len && ib_duck_same_identifier(argument_name(in->fn, i), *name)) {
            *index = i;
            *found = true;
            break;
        }
    }
    return OK;
}

static DUCKDB_V2_ERROR function_bind_get_arg_name(bind_handle info, idx_t index,
                                                  duckdb_v2_identifier_t *name, error_handle *err) {
    ib_duck_bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !name || index >= in->fn->desc.argc + in->fn->keywords.count)
        return ib_duck_error(err, "invalid DuckDB argument index or name output");
    *name = argument_name(in->fn, index);
    return OK;
}

static bool omitted(const ib_duck_bind_input *in, idx_t index) {
    if (in->fn->desc.kind == IB_TABLE) return !(in->constants & (UINT64_C(1) << index));
    return (in->fn->desc.flags & IB_PARAMETERS) && !((in->fn->present >> index) & 1);
}

static DUCKDB_V2_ERROR function_bind_get_arg_type(bind_handle info, idx_t index,
                                                  duckdb_v2_logical_type_handle *type, error_handle *err) {
    ib_duck_bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !type || index >= in->fn->desc.argc + in->fn->keywords.count)
        return ib_duck_error(err, "invalid DuckDB argument index or type output");
    ib_duck_function *fn = in->fn;
    // A fixed aggregate's init frame carries no vectors. Its parameter
    // types live in the signature. ANY always has a typed input vector.
    logical *t;
    if (fn->desc.kind == PRAGMA_KIND) return ib_value_type(in->defaults[index], type, err);
    if (index >= fn->desc.argc)
        t = ib_logical(ib_duck_type(in->types, fn->keywords.fields[index - fn->desc.argc].type));
    else if (!ib_any_parameter(fn->desc.args[index])) t = ib_retain(fn->arguments[index]);
    else if (omitted(in, index))
        return ib_value_type(in->defaults[index], type, err);
    else t = ib_argument(fn, in->types, index, &in->args[index]);
    *type = t ? &t->handle : NULL;
    return *type ? OK : ib_duck_error(err, "cannot copy DuckDB argument type");
}

static DUCKDB_V2_ERROR function_bind_get_arg_value(bind_handle info, idx_t index,
                                                   duckdb_v2_value_handle *value, error_handle *err) {
    ib_duck_bind_input *in = info ? info->internal_ptr : NULL;
    if (!in || !value || index >= in->fn->desc.argc + in->fn->keywords.count)
        return ib_duck_error(err, "invalid DuckDB argument index or value output");
    if (in->fn->desc.kind == PRAGMA_KIND) {
        *value = ib_duck_value_copy(in->defaults[index]);
        return OK;
    }
    idx_t slot = index < in->fn->desc.argc ? index : in->fn->desc.argc;
    if (omitted(in, slot)) {
        *value = ib_duck_value_copy(in->defaults[slot]);
    } else if ((in->constants >> slot) & 1) {
        logical *t = ib_argument(in->fn, in->types, slot, &in->args[slot]);
        *value = ib_duck_value(t, &in->args[slot]);
        ib_release(t);
        if (*value && index >= in->fn->desc.argc) {
            value_handle packed = *value;
            const duckdb_ext_api_v2 *api = ib_duck_settings(in->fn->context->internal_ptr)->api;
            DUCKDB_V2_ERROR status = api->duckdb_v2_value_get_child(packed, index - slot, value, err);
            ib_duck_value_destroy(&packed);
            if (status) return status;
        }
    } else {
        return ib_duck_fail(err, DUCKDB_V2_ERROR_INPUT_INVALID, "DuckDB argument is not constant");
    }
    return *value ? OK : ib_duck_error(err, "cannot copy DuckDB argument");
}

static DUCKDB_V2_ERROR scalar_function_bind_set_bind_data(duckdb_v2_scalar_function_bind_info_handle info,
                                                          duckdb_v2_opaque *data, error_handle *err) {
    return ib_duck_take_data(info ? info->internal_ptr : NULL, data, err);
}

typedef duckdb_v2_scalar_function_init_info_handle init_handle;

static DUCKDB_V2_ERROR scalar_function_init_get_user_data(init_handle info, void **data, error_handle *err) {
    ib_duck_scalar_state *state = info ? info->internal_ptr : NULL;
    if (!state || !data) return ib_duck_error(err, "invalid DuckDB scalar init user data output");
    *data = state->fn->user.ptr;
    return OK;
}

static DUCKDB_V2_ERROR scalar_function_init_get_bind_data(init_handle info, void **data, error_handle *err) {
    ib_duck_scalar_state *state = info ? info->internal_ptr : NULL;
    if (!state || !data) return ib_duck_error(err, "invalid DuckDB scalar init bind data output");
    *data = state->bind.ptr;
    return OK;
}

static DUCKDB_V2_ERROR scalar_function_init_set_init_data(init_handle info, duckdb_v2_opaque *data, error_handle *err) {
    ib_duck_scalar_state *state = info ? info->internal_ptr : NULL;
    return ib_duck_take_data(state ? &state->local : NULL, data, err);
}

static ib_duck_bind_input scalar_input(ib_duck_function *fn, ib_call *call, ib_registry *view) {
    return (ib_duck_bind_input){fn, call->args, *(const uint64_t *)call->other, ib_input_types(fn, call, view),
                                fn->positional, fn->defaults, NULL};
}

int32_t ib_duck_scalar_start(ib_call *call, ib_duck_scalar_state *state) {
    ib_duck_function *fn = state->fn;
    if (fn->scalar_bind) {
        ib_registry view;
        ib_duck_bind_input input = scalar_input(fn, call, &view);
        if (!input.types) return 0;
        struct _duckdb_v2_function_bind_info info = {&input};
        struct _duckdb_v2_scalar_function_bind_info result = {&state->bind};
        ib_duck_error_slot slot = {0};
        error_handle err = ib_duck_begin(&slot);
        fn->scalar_bind(&info, &result, fn->context, &err);
        if (!ib_duck_finish(call, &err)) return 0;
    }
    if (fn->scalar_init && !ib_duck_null_default(fn)) {
        struct _duckdb_v2_scalar_function_init_info info = {state};
        ib_duck_error_slot slot = {0};
        error_handle err = ib_duck_begin(&slot);
        fn->scalar_init(&info, fn->context, &err);
        if (!ib_duck_finish(call, &err)) return 0;
    }
    return 1;
}

// Resolved shapes are local to the schema returned to the host. Never intern
// a query-specific type in the module's frozen registry.
typedef struct {
    ib_registry registry;
    ib_field field;
} scalar_schema;

static void free_schema(void *owner) {
    scalar_schema *schema = owner;
    ib_registry_clear(&schema->registry);
    free(schema);
}

static DUCKDB_V2_ERROR scalar_function_resolve_types_set_return_type(
        duckdb_v2_scalar_function_resolve_types_info_handle info, type_handle type, error_handle *err) {
    scalar_schema *schema = info ? info->internal_ptr : NULL;
    if (!schema || !type) return ib_duck_error(err, "invalid DuckDB scalar result type");
    uint64_t tag = ib_duck_type_id(&schema->registry, type);
    if (!tag) return ib_duck_error(err, "expected a concrete DuckDB scalar result type");
    schema->field.type = tag;
    return OK;
}

static int32_t resolve_scalar(ib_call *call) {
    ib_duck_invocation inv;
    ib_duck_function *fn = ib_duck_signature(&inv, call->user, call);
    if (!fn) return 0;
    ib_registry view;
    ib_duck_bind_input input = scalar_input(fn, call, &view);
    if (!input.types) return 0;
    scalar_schema *schema = calloc(1, sizeof(*schema));
    if (!schema) {
        snprintf(call->error, IB_ERROR_SIZE, "cannot allocate DuckDB scalar schema");
        return 0;
    }
    call->owner = schema;
    call->release = free_schema;
    struct _duckdb_v2_function_bind_info info = {&input};
    struct _duckdb_v2_scalar_function_resolve_types_info result = {schema};
    ib_duck_error_slot slot = {0};
    error_handle err = ib_duck_begin(&slot);
    input.fn->resolve_types(&info, &result, input.fn->context, &err);
    if (!ib_duck_finish(call, &err)) return 0;
    if (!schema->field.type) schema->field.type = ib_duck_type_id(&schema->registry, &input.fn->result->handle);
    if (!schema->field.type) {
        snprintf(call->error, IB_ERROR_SIZE, "DuckDB scalar resolver returned no concrete type");
        return 0;
    }
    schema->field.name = "result";
    *(ib_table_schema *)call->out = (ib_table_schema){1, &schema->field, schema->registry.count, schema->registry.types};
    return 1;
}

DUCKDB_V2_ERROR ib_duck_scalar_prepare(ib_duck_function *fn, error_handle *err) {
    if (!fn->exec) return ib_duck_error(err, "missing DuckDB scalar exec callback");
    if (fn->resolve_types) {
        fn->desc.result = IB_ANY;
        fn->desc.init = resolve_scalar;
        fn->desc.flags |= IB_RESOLVE_SCALAR;
    } else if (fn->desc.result == IB_ANY) {
        return ib_duck_error(err, "DuckDB scalar ANY result requires a type resolver");
    }
    if (fn->scalar_bind || fn->resolve_types) fn->desc.flags |= IB_CONSTANT_ARGUMENTS;
    fn->desc.scalar = ib_duck_scalar;
    return OK;
}

void ib_duck_callbacks_api(duckdb_ext_api_v2 *api) {
#define INSTALL(name) api->duckdb_v2_##name = name
    INSTALL(function_bind_get_user_data);
    INSTALL(function_bind_set_bind_data);
    INSTALL(function_bind_get_arg_count);
    INSTALL(function_bind_get_arg_type);
    INSTALL(function_bind_get_arg_value);
    INSTALL(function_bind_get_arg_name);
    INSTALL(function_bind_get_arg_index);
    INSTALL(scalar_function_bind_set_bind_data);
    INSTALL(scalar_function_init_get_user_data);
    INSTALL(scalar_function_init_get_bind_data);
    INSTALL(scalar_function_init_set_init_data);
    INSTALL(scalar_function_resolve_types_set_return_type);
}
