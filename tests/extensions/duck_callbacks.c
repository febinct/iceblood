// Build one extension against the public v2 API and exercise it on both hosts.
#define DUCKDB_EXTENSION_NAME duck_callbacks
#define DUCKDB_EXTENSION_API_VERSION_UNSTABLE
#include <duckdb_extension_v2.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

typedef duckdb_v2_error_info_handle *error_slot;
typedef duckdb_v2_function_bind_info_handle bind_info;
typedef duckdb_v2_context_handle context;
#define CALL(fn, ...) do { if (duckdb_v2_##fn(__VA_ARGS__, err)) return; } while (0)
#define TEXT(s) (duckdb_v2_str){s, sizeof(s) - 1}

static atomic_int live;

static void fail(error_slot err, const char *message) {
    duckdb_v2_str text = {message, strlen(message)};
    duckdb_v2_error_info_set_code(*err, DUCKDB_V2_ERROR_INPUT_INVALID);
    duckdb_v2_error_info_set_text(*err, &text);
}

static void release(void *ptr) {
    --live;
    free(ptr);
}

static duckdb_v2_opaque number(int64_t x) {
    int64_t *p = malloc(sizeof(*p));
    if (p) {
        ++live;
        *p = x;
    }
    return (duckdb_v2_opaque){.ptr = p, .destroy = release};
}

static void close_fixture(void *ptr) {
    fprintf(stderr, "callbacks close: %d live\n", ptr == &live ? atomic_load(&live) : -1);
}

static void resolve(bind_info info, duckdb_v2_scalar_function_resolve_types_info_handle result,
                    context ctx, error_slot err) {
    (void)ctx;
    duckdb_v2_logical_type_handle type;
    CALL(function_bind_get_arg_type, info, 0, &type);
    CALL(scalar_function_resolve_types_set_return_type, result, type);
    duckdb_v2_logical_type_destroy(&type);
}

static void identity(duckdb_v2_scalar_function_exec_info_handle info, context ctx, error_slot err) {
    (void)ctx;
    duckdb_v2_vector_handle src, dst;
    CALL(scalar_function_exec_get_arg, info, 0, &src);
    CALL(scalar_function_exec_get_result, info, &dst);
    CALL(vector_reference, dst, src);
}

// A different value on every callback exposes repeated evaluations of a
// statement-stable constant, even when the host invokes it one row at a time.
static void stamp(duckdb_v2_scalar_function_exec_info_handle info, context ctx, error_slot err) {
    (void)ctx;
    static atomic_int invoked;
    idx_t count;
    void *out;
    duckdb_v2_vector_handle arg, result;
    duckdb_v2_vector_view v;
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(scalar_function_exec_get_arg, info, 0, &arg);
    CALL(vector_get_view, arg, &v);
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(vector_set_size, result, count);
    CALL(vector_get_data_mutable, result, &out);
    int64_t delta = ++invoked;
    for (idx_t i = 0; i < count; ++i)
        ((int64_t *)out)[i] = ((const int64_t *)v.data)[v.sel ? v.sel[i] : i] + delta;
}

// This result shape is absent from both the registration and the inputs.
static void list_type(bind_info info, duckdb_v2_scalar_function_resolve_types_info_handle result,
                      context ctx, error_slot err) {
    (void)info;
    duckdb_v2_factory_handle factory;
    duckdb_v2_logical_type_handle type;
    CALL(context_get_factory, ctx, &factory);
    CALL(factory_create_type_from_text, factory, &TEXT("BIGINT[]"), &type);
    CALL(scalar_function_resolve_types_set_return_type, result, type);
    duckdb_v2_logical_type_destroy(&type);
}

static void missing(duckdb_v2_scalar_function_exec_info_handle info, context ctx, error_slot err) {
    (void)ctx;
    idx_t count;
    duckdb_v2_vector_handle result;
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(vector_set_size, result, count);
    for (idx_t i = 0; i < count; ++i) CALL(vector_set_null, result, i);
}

static void bind_scalar(bind_info info, duckdb_v2_scalar_function_bind_info_handle result,
                        context ctx, error_slot err) {
    (void)ctx;
    idx_t index;
    bool found, missing;
    void *user;
    CALL(function_bind_get_user_data, info, &user);
    CALL(function_bind_get_arg_index, info, &TEXT("x"), &index, &found);
    if (found || user != &live) return fail(err, "wrong scalar bind metadata");
    CALL(function_bind_get_arg_index, info, &TEXT("DELTA"), &index, &found);
    if (!found || index != 1) return fail(err, "missing scalar argument");
    duckdb_v2_value_handle value;
    CALL(function_bind_get_arg_value, info, index, &value);
    int64_t n = 29;
    CALL(value_is_null, value, &missing);
    if (!missing) CALL(value_get_bigint, value, &n);
    duckdb_v2_value_destroy(&value);
    duckdb_v2_opaque data = number(n);
    CALL(scalar_function_bind_set_bind_data, result, &data);
    if (n == -1) fail(err, "rejected at bind");
}

static void init_scalar(duckdb_v2_scalar_function_init_info_handle info, context ctx, error_slot err) {
    (void)ctx;
    void *user, *bind;
    CALL(scalar_function_init_get_user_data, info, &user);
    CALL(scalar_function_init_get_bind_data, info, &bind);
    if (user != &live || !bind) return fail(err, "wrong scalar init data");
    duckdb_v2_opaque data = number(*(int64_t *)bind + 1);
    CALL(scalar_function_init_set_init_data, info, &data);
    if (*(int64_t *)bind == -2) fail(err, "rejected at init");
}

static void execute(duckdb_v2_scalar_function_exec_info_handle info, context ctx, error_slot err) {
    (void)ctx;
    void *bind, *local, *out;
    idx_t count;
    duckdb_v2_vector_handle arg, result;
    duckdb_v2_vector_view v;
    CALL(scalar_function_exec_get_bind_data, info, &bind);
    CALL(scalar_function_exec_get_init_data, info, &local);
    if (!bind || !local || *(int64_t *)bind + 1 != *(int64_t *)local) return fail(err, "wrong scalar exec data");
    if (*(int64_t *)bind == -3) return fail(err, "rejected at exec");
    CALL(scalar_function_exec_get_row_count, info, &count);
    CALL(scalar_function_exec_get_arg, info, 0, &arg);
    CALL(vector_flatten, arg);
    CALL(vector_get_view, arg, &v);
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(vector_set_size, result, count);
    CALL(vector_get_data_mutable, result, &out);
    for (idx_t i = 0; i < count; ++i)
        ((int64_t *)out)[i] = ((const int64_t *)v.data)[v.sel ? v.sel[i] : i] + *(int64_t *)local;
}

static void bind_aggregate(bind_info info, duckdb_v2_aggregate_function_bind_info_handle result,
                           context ctx, error_slot err) {
    (void)ctx;
    idx_t fixed, named;
    CALL(function_bind_get_arg_count, info, &fixed, NULL, &named, NULL);
    if (fixed != 1 || named != 1) return fail(err, "wrong aggregate bind counts");
    duckdb_v2_logical_type_handle type;
    CALL(function_bind_get_arg_type, info, 0, &type);
    CALL(aggregate_function_bind_set_return_type, result, type);
    duckdb_v2_logical_type_destroy(&type);
    duckdb_v2_value_handle value;
    int64_t factor;
    CALL(function_bind_get_arg_value, info, 1, &value);
    CALL(value_get_bigint, value, &factor);
    duckdb_v2_value_destroy(&value);
    duckdb_v2_opaque data = number(factor);
    CALL(function_bind_set_bind_data, info, &data);
}

#define CHECK_BIND(phase) \
    void *bind; \
    CALL(aggregate_function_##phase##_get_bind_data, info, &bind); \
    if (!bind || (*(int64_t *)bind != 3 && *(int64_t *)bind != 5)) return fail(err, "wrong aggregate " #phase " data")

static void size(duckdb_v2_aggregate_function_size_info_handle info, error_slot err) {
    CHECK_BIND(size);
    CALL(aggregate_function_size_set_state_size, info, sizeof(int64_t));
}

static void init(duckdb_v2_aggregate_function_init_info_handle info, error_slot err) {
    CHECK_BIND(init);
    void **states;
    idx_t n;
    CALL(aggregate_function_init_get_states, info, &states);
    CALL(aggregate_function_init_get_state_count, info, &n);
    for (idx_t i = 0; i < n; ++i) *(int64_t *)states[i] = 0;
}

static void update(duckdb_v2_aggregate_function_update_info_handle info, error_slot err) {
    CHECK_BIND(update);
    void **states;
    idx_t n, fixed, named;
    CALL(aggregate_function_update_get_states, info, &states);
    CALL(aggregate_function_update_get_row_count, info, &n);
    CALL(aggregate_function_update_get_arg_count, info, &fixed, NULL, &named, NULL);
    if (fixed != 1 || named != 1) return fail(err, "wrong aggregate update counts");
    duckdb_v2_vector_handle arg;
    duckdb_v2_vector_view x, factor;
    CALL(aggregate_function_update_get_arg, info, 0, &arg);
    CALL(vector_flatten, arg);
    CALL(vector_get_view, arg, &x);
    CALL(aggregate_function_update_get_arg, info, 1, &arg);
    CALL(vector_flatten, arg);
    CALL(vector_get_view, arg, &factor);
    for (idx_t i = 0; i < n; ++i) {
        int64_t value = ((const int64_t *)x.data)[x.sel ? x.sel[i] : i];
        if (value == -9) return fail(err, "rejected at update");
        *(int64_t *)states[i] += value * ((const int64_t *)factor.data)[factor.sel ? factor.sel[i] : i];
    }
}

static void combine(duckdb_v2_aggregate_function_combine_info_handle info, error_slot err) {
    CHECK_BIND(combine);
    void **sources, **targets;
    idx_t n;
    CALL(aggregate_function_combine_get_sources, info, &sources);
    CALL(aggregate_function_combine_get_targets, info, &targets);
    CALL(aggregate_function_combine_get_state_count, info, &n);
    for (idx_t i = 0; i < n; ++i) *(int64_t *)targets[i] += *(int64_t *)sources[i];
}

static void finalize(duckdb_v2_aggregate_function_finalize_info_handle info, error_slot err) {
    CHECK_BIND(finalize);
    void **states, *out;
    idx_t n, offset;
    duckdb_v2_vector_handle result;
    CALL(aggregate_function_finalize_get_states, info, &states);
    CALL(aggregate_function_finalize_get_state_count, info, &n);
    CALL(aggregate_function_finalize_get_result_offset, info, &offset);
    CALL(aggregate_function_finalize_get_result, info, &result);
    CALL(vector_set_size, result, offset + n);
    CALL(vector_get_data_mutable, result, &out);
    for (idx_t i = 0; i < n; ++i) ((int64_t *)out)[offset + i] = *(int64_t *)states[i];
}

static void destroy(duckdb_v2_aggregate_function_destroy_info_handle info, error_slot err) {
    void *bind;
    CALL(aggregate_function_destroy_get_bind_data, info, &bind);
    if (!bind || (*(int64_t *)bind != 3 && *(int64_t *)bind != 5)) ++live;
}

static void variadic(duckdb_v2_scalar_function_exec_info_handle info, context ctx, error_slot err) {
    (void)ctx;
    idx_t fixed, rest, named, extra, n;
    CALL(scalar_function_exec_get_arg_count, info, &fixed, &rest, &named, &extra);
    if (fixed != 1 || named != 1) return fail(err, "wrong variadic counts");
    CALL(scalar_function_exec_get_row_count, info, &n);
    duckdb_v2_vector_handle result, arg;
    CALL(scalar_function_exec_get_result, info, &result);
    CALL(vector_set_size, result, n);
    void *out;
    CALL(vector_get_data_mutable, result, &out);
    int64_t *values = out;
    for (idx_t i = 0; i < n; ++i) values[i] = 0;
    for (idx_t k = 0; k < fixed + rest + named + extra; ++k) {
        duckdb_v2_vector_view view;
        CALL(scalar_function_exec_get_arg, info, k, &arg);
        CALL(vector_flatten, arg);
        CALL(vector_get_view, arg, &view);
        for (idx_t i = 0; i < n; ++i)
            values[i] += (int64_t)(k + 1) * ((const int64_t *)view.data)[view.sel ? view.sel[i] : i];
    }
}

static void pragma_query(bind_info info, duckdb_v2_pragma_function_query_info_handle result,
                         context ctx, error_slot err) {
    (void)ctx;
    duckdb_v2_value_handle value;
    int64_t x;
    CALL(function_bind_get_arg_value, info, 0, &value);
    CALL(value_get_bigint, value, &x);
    duckdb_v2_value_destroy(&value);
    if (x < 0) return fail(err, "negative pragma");
    char sql[80];
    int n = snprintf(sql, sizeof(sql), "select %lld as answer", (long long)x);
    duckdb_v2_str query = {sql, (idx_t)n};
    CALL(pragma_function_query_set_query, result, &query);
}

static void offset_cast(duckdb_v2_cast_function_exec_info_handle info, context ctx, error_slot err) {
    (void)ctx;
    duckdb_v2_vector_handle input, output;
    duckdb_v2_vector_view view;
    idx_t n;
    DUCKDB_V2_CAST_MODE mode;
    CALL(cast_function_exec_get_row_count, info, &n);
    CALL(cast_function_exec_get_mode, info, &mode);
    CALL(cast_function_exec_get_input, info, &input);
    CALL(cast_function_exec_get_output, info, &output);
    CALL(vector_flatten, input);
    CALL(vector_get_view, input, &view);
    CALL(vector_set_size, output, n);
    void *out;
    CALL(vector_get_data_mutable, output, &out);
    for (idx_t i = 0; i < n; ++i) {
        int64_t x = ((const int64_t *)view.data)[view.sel ? view.sel[i] : i];
        if (x < 0 && mode == DUCKDB_V2_CAST_MODE_NORMAL) return fail(err, "negative callback offset");
        if (x < 0) CALL(vector_set_null, output, i);
        else ((int64_t *)out)[i] = x + 8;
    }
}

static void extra_signatures(duckdb_v2_extension_handle extension, duckdb_v2_factory_handle factory,
                             duckdb_v2_logical_type_handle bigint, duckdb_v2_logical_type_handle any, error_slot err) {
    duckdb_v2_scalar_function_handle f;
    duckdb_v2_function_signature_handle sig;
    duckdb_v2_value_handle three;
    CALL(value_create_bigint, factory, 3, &three);
    CALL(scalar_function_create, factory, &f);
    CALL(scalar_function_set_name, f, &TEXT("callback_variadic"));
    CALL(scalar_function_get_signature, f, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("x"), bigint, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
    CALL(function_signature_add_parameter, sig, &TEXT("rest"), bigint, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_VARIADIC);
    CALL(function_signature_add_parameter, sig, &TEXT("delta"), bigint, three, DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY);
    CALL(function_signature_add_parameter, sig, &TEXT("keys"), any, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_VARIADIC);
    CALL(function_signature_set_return_type, sig, bigint);
    CALL(scalar_function_set_exec_callback, f, variadic);
    CALL(extension_register_scalar_function, extension, f);
    duckdb_v2_scalar_function_destroy(&f);
    duckdb_v2_value_destroy(&three);

    duckdb_v2_logical_type_handle pair;
    CALL(factory_create_type_from_text, factory, &TEXT("BIGINT[2]"), &pair);
    CALL(scalar_function_create, factory, &f);
    CALL(scalar_function_set_name, f, &TEXT("callback_pair"));
    CALL(scalar_function_get_signature, f, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("pair"), pair, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(function_signature_set_return_type, sig, pair);
    CALL(scalar_function_set_exec_callback, f, identity);
    CALL(extension_register_scalar_function, extension, f);
    duckdb_v2_scalar_function_destroy(&f);
    duckdb_v2_logical_type_destroy(&pair);

    duckdb_v2_pragma_function_handle pragma;
    CALL(pragma_function_create, factory, &pragma);
    CALL(pragma_function_set_name, pragma, &TEXT("callback_answer"));
    CALL(pragma_function_get_signature, pragma, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("n"), bigint, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
    CALL(pragma_function_set_query_callback, pragma, pragma_query);
    CALL(extension_register_pragma_function, extension, pragma);
    duckdb_v2_pragma_function_destroy(&pragma);

    duckdb_v2_custom_type_handle type;
    CALL(custom_type_create, factory, &type);
    CALL(custom_type_set_name, type, &TEXT("callback_offset"));
    CALL(custom_type_set_base_type, type, bigint);
    CALL(extension_register_custom_type, extension, type);
    duckdb_v2_custom_type_destroy(&type);
    duckdb_v2_logical_type_handle offset;
    CALL(factory_create_type_with_alias, factory, bigint, &TEXT("callback_offset"), &offset);
    duckdb_v2_cast_function_handle cast;
    CALL(cast_function_create, factory, &cast);
    CALL(cast_function_set_source_type, cast, bigint);
    CALL(cast_function_set_target_type, cast, offset);
    CALL(cast_function_set_exec_callback, cast, offset_cast);
    CALL(extension_register_cast_function, extension, cast);
    duckdb_v2_cast_function_destroy(&cast);
    duckdb_v2_logical_type_destroy(&offset);
}

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_v2_extension_handle extension, context ctx, error_slot err) {
    duckdb_v2_factory_handle factory;
    duckdb_v2_function_signature_handle sig;
    duckdb_v2_logical_type_handle bigint, any;
    CALL(context_get_factory, ctx, &factory);
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_BIGINT, NULL, NULL, 0, &bigint);
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_ANY, NULL, NULL, 0, &any);
    duckdb_v2_scalar_function_handle f;
    CALL(scalar_function_create, factory, &f);
    CALL(scalar_function_set_name, f, &TEXT("callback_stamp"));
    CALL(scalar_function_get_signature, f, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("x"), bigint, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(function_signature_set_return_type, sig, bigint);
    CALL(scalar_function_set_property, f, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
         DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE);
    CALL(scalar_function_set_property, f, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
         DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT_WITHIN_QUERY);
    CALL(scalar_function_set_exec_callback, f, stamp);
    CALL(extension_register_scalar_function, extension, f);
    duckdb_v2_scalar_function_destroy(&f);

    CALL(scalar_function_create, factory, &f);
    CALL(scalar_function_set_name, f, &TEXT("callback_identity"));
    CALL(scalar_function_get_signature, f, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("x"), any, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(function_signature_set_return_type, sig, any);
    CALL(scalar_function_set_resolve_types_callback, f, resolve);
    CALL(scalar_function_set_exec_callback, f, identity);
    CALL(extension_register_scalar_function, extension, f);
    duckdb_v2_scalar_function_destroy(&f);

    CALL(scalar_function_create, factory, &f);
    CALL(scalar_function_set_name, f, &TEXT("callback_missing"));
    CALL(scalar_function_get_signature, f, &sig);
    CALL(function_signature_set_return_type, sig, any);
    CALL(scalar_function_set_resolve_types_callback, f, list_type);
    CALL(scalar_function_set_exec_callback, f, missing);
    CALL(extension_register_scalar_function, extension, f);
    duckdb_v2_scalar_function_destroy(&f);
    extra_signatures(extension, factory, bigint, any, err);
    duckdb_v2_logical_type_destroy(&any);

    duckdb_v2_logical_type_handle text;
    CALL(factory_create_type_from_id, factory, DUCKDB_V2_LOGICAL_TYPE_ID_VARCHAR, NULL, NULL, 0, &text);
    CALL(scalar_function_create, factory, &f);
    CALL(scalar_function_set_name, f, &TEXT("callback_uncollated"));
    CALL(scalar_function_get_signature, f, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("x"), text, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
    CALL(function_signature_add_parameter, sig, &TEXT("y"), text, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
    CALL(function_signature_set_return_type, sig, text);
    CALL(scalar_function_set_property, f, DUCKDB_V2_FUNCTION_PROPERTY_COLLATION_HANDLING,
         DUCKDB_V2_FUNCTION_PROPERTY_COLLATION_HANDLING_IGNORE);
    CALL(scalar_function_set_exec_callback, f, identity);
    CALL(extension_register_scalar_function, extension, f);
    duckdb_v2_scalar_function_destroy(&f);
    duckdb_v2_logical_type_destroy(&text);

    CALL(scalar_function_create, factory, &f);
    CALL(scalar_function_set_name, f, &TEXT("callback_shift"));
    duckdb_v2_opaque user = {.ptr = &live, .destroy = close_fixture};
    CALL(scalar_function_set_user_data, f, &user);
    CALL(scalar_function_get_signature, f, &sig);
    CALL(function_signature_add_parameter, sig, &TEXT("x"), bigint, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(function_signature_add_parameter, sig, &TEXT("delta"), bigint, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_STANDARD);
    CALL(function_signature_set_return_type, sig, bigint);
    CALL(scalar_function_set_property, f, DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING,
         DUCKDB_V2_FUNCTION_PROPERTY_NULL_HANDLING_SPECIAL);
    CALL(scalar_function_set_bind_callback, f, bind_scalar);
    CALL(scalar_function_set_init_callback, f, init_scalar);
    CALL(scalar_function_set_exec_callback, f, execute);
    CALL(extension_register_scalar_function, extension, f);
    duckdb_v2_scalar_function_destroy(&f);

    duckdb_v2_aggregate_function_handle a;
    duckdb_v2_value_handle three;
    CALL(aggregate_function_create, factory, &a);
    CALL(aggregate_function_set_name, a, &TEXT("callback_total"));
    CALL(aggregate_function_get_signature, a, &sig);
    CALL(value_create_bigint, factory, 3, &three);
    CALL(function_signature_add_parameter, sig, &TEXT("x"), bigint, NULL, DUCKDB_V2_FUNCTION_PARAMETER_KIND_POSITIONAL_ONLY);
    CALL(function_signature_add_parameter, sig, &TEXT("factor"), bigint, three, DUCKDB_V2_FUNCTION_PARAMETER_KIND_NAMED_ONLY);
    duckdb_v2_value_destroy(&three);
    CALL(function_signature_set_return_type, sig, bigint);
    duckdb_v2_logical_type_destroy(&bigint);
    CALL(aggregate_function_set_property, a, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
         DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_CONSISTENT_WITHIN_QUERY);
    CALL(aggregate_function_set_property, a, DUCKDB_V2_FUNCTION_PROPERTY_STABILITY,
         DUCKDB_V2_FUNCTION_PROPERTY_STABILITY_VOLATILE);
    CALL(aggregate_function_set_bind_callback, a, bind_aggregate);
    CALL(aggregate_function_set_size_callback, a, size);
    CALL(aggregate_function_set_init_callback, a, init);
    CALL(aggregate_function_set_update_callback, a, update);
    CALL(aggregate_function_set_combine_callback, a, combine);
    CALL(aggregate_function_set_finalize_callback, a, finalize);
    CALL(aggregate_function_set_destroy_callback, a, destroy);
    CALL(extension_register_aggregate_function, extension, a);
    duckdb_v2_aggregate_function_destroy(&a);
}
