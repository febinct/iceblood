// A stable C extension that queries through an independently opened connection.
#define DUCKDB_EXTENSION_NAME duck_query_v1
#define DUCKDB_API_ALLOW_DEPRECATED 1
#include <duckdb_extension.h>
#include "../../extensions/duckdb/v1/arrow.h"
#include <stdio.h>
#include <string.h>

DUCKDB_EXTENSION_EXTERN

#define CHECK(test) ((test) ? true : (fprintf(stderr, "nested SQL check failed: %s\n", #test), false))

static bool legacy_values(duckdb_connection con) {
    duckdb_result r;
    if (duckdb_query(con, "select -4::smallint as n, null::bigint as missing, 'long string from a query' as words, "
                          "12.34::decimal(7,2) as amount, unhex('00ff') as bytes", &r) != DuckDBSuccess) {
        fprintf(stderr, "legacy query failed: %s\n", duckdb_result_error(&r));
        duckdb_destroy_result(&r);
        return false;
    }
    duckdb_string words = duckdb_value_string(&r, 2, 0);
    duckdb_decimal amount = duckdb_value_decimal(&r, 3, 0);
    duckdb_blob bytes = duckdb_value_blob(&r, 4, 0);
    int16_t *numbers = duckdb_column_data(&r, 0);
    bool *missing = duckdb_nullmask_data(&r, 1);
    char *text = duckdb_value_varchar_internal(&r, 2, 0);
    bool ok = CHECK(duckdb_row_count(&r) == 1 && duckdb_column_count(&r) == 5) &&
              CHECK(numbers && *numbers == -4) && CHECK(missing && *missing) &&
              CHECK(duckdb_value_is_null(&r, 1, 0) && !duckdb_value_is_null(&r, 0, 0)) &&
              CHECK(duckdb_value_int64(&r, 0, 0) == -4 && duckdb_value_int32(&r, 1, 0) == 0) &&
              CHECK(amount.width == 7 && amount.scale == 2 && amount.value.lower == 1234) &&
              CHECK(text && strcmp(text, "long string from a query") == 0);
    duckdb_destroy_result(&r);
    ok = ok && CHECK(words.size == strlen("long string from a query") &&
                     !memcmp(words.data, "long string from a query", words.size)) &&
         CHECK(bytes.size == 2 && !memcmp(bytes.data, "\0\xff", 2));
    duckdb_free(words.data);
    duckdb_free(bytes.data);
    return ok;
}

static bool geometry_result(duckdb_connection con) {
    duckdb_result r;
    if (duckdb_query(con, "select st_setcrs(st_point(10, 20), 'EPSG:4326') as g, "
                          "st_aswkb(st_point(10, 20)) as wkb", &r) != DuckDBSuccess) {
        fprintf(stderr, "geometry query failed: %s\n", duckdb_result_error(&r));
        duckdb_destroy_result(&r);
        return false;
    }
    duckdb_logical_type type = duckdb_column_logical_type(&r, 0);
    duckdb_data_chunk chunk = duckdb_fetch_chunk(r);
    duckdb_destroy_result(&r);
    char *crs = duckdb_geometry_type_get_crs(type);
    bool ok = CHECK(duckdb_get_type_id(type) == DUCKDB_TYPE_GEOMETRY) &&
              CHECK(crs && !strcmp(crs, "EPSG:4326")) && CHECK(chunk && duckdb_data_chunk_get_size(chunk) == 1);
    duckdb_destroy_logical_type(&type);
    duckdb_free(crs);
    if (ok) {
        duckdb_string_t *g = duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 0));
        duckdb_string_t *wkb = duckdb_vector_get_data(duckdb_data_chunk_get_vector(chunk, 1));
        ok = CHECK(g && wkb && duckdb_string_t_length(*g) == 21 && duckdb_string_t_length(*wkb) == 21 &&
                   !memcmp(duckdb_string_t_data(g), duckdb_string_t_data(wkb), 21));
    }
    duckdb_destroy_data_chunk(&chunk);
    return ok;
}

static bool nested_values(duckdb_connection con) {
    duckdb_result r;
    if (duckdb_query(con, "select ['long string in list', null] as names", &r) != DuckDBSuccess) {
        fprintf(stderr, "nested query failed: %s\n", duckdb_result_error(&r));
        duckdb_destroy_result(&r);
        return false;
    }
    duckdb_logical_type list = duckdb_column_logical_type(&r, 0);
    duckdb_data_chunk chunk = duckdb_result_get_chunk(r, 0);
    bool ok = duckdb_result_chunk_count(r) == 1 && !duckdb_result_get_chunk(r, 1);
    duckdb_destroy_result(&r);
    ok = ok && list && duckdb_get_type_id(list) == DUCKDB_TYPE_LIST && chunk && duckdb_data_chunk_get_size(chunk) == 1;
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type expected = duckdb_create_list_type(text);
    duckdb_vector retained = duckdb_create_vector(expected, 1);
    if (ok) duckdb_vector_reference_vector(retained, duckdb_data_chunk_get_vector(chunk, 0));
    duckdb_destroy_logical_type(&text);
    duckdb_destroy_logical_type(&expected);
    duckdb_destroy_logical_type(&list);
    duckdb_destroy_data_chunk(&chunk);
    if (ok && duckdb_list_vector_get_size(retained) == 2) {
        duckdb_vector v = duckdb_list_vector_get_child(retained);
        duckdb_string_t *words = duckdb_vector_get_data(v);
        ok = duckdb_string_t_length(words[0]) == strlen("long string in list") &&
             !memcmp(duckdb_string_t_data(words), "long string in list", strlen("long string in list")) &&
             !duckdb_validity_row_is_valid(duckdb_vector_get_validity(v), 1);
    } else ok = false;
    duckdb_destroy_vector(&retained);
    return ok;
}

static bool export_list(duckdb_connection con) {
    duckdb_result r;
    if (duckdb_query(con, "select v from (values (['key', null]), ([]::varchar[]), (null)) t(v)", &r)) {
        duckdb_destroy_result(&r);
        return false;
    }
    duckdb_arrow_options options = duckdb_result_get_arrow_options(&r);
    const char *name = duckdb_column_name(&r, 0);
    duckdb_logical_type type = duckdb_column_logical_type(&r, 0);
    struct ArrowSchema schema = {0};
    struct ArrowArray batch = {0};
    duckdb_error_data error = duckdb_to_arrow_schema(options, &type, &name, 1, &schema);
    duckdb_destroy_logical_type(&type);
    duckdb_data_chunk chunk = duckdb_fetch_chunk(r);
    if (!error && chunk) error = duckdb_data_chunk_to_arrow(options, chunk, &batch);
    duckdb_destroy_data_chunk(&chunk);
    duckdb_destroy_arrow_options(&options);
    duckdb_destroy_result(&r);
    bool ok = CHECK(!error && schema.n_children == 1 && batch.n_children == 1 && batch.length == 3);
    if (ok) {
        struct ArrowSchema *field = schema.children[0];
        struct ArrowArray *list = batch.children[0];
        const int32_t *offsets = list->buffers[1];
        ok = CHECK(!strcmp(field->format, "+l") && field->n_children == 1 && !strcmp(field->children[0]->format, "u")) &&
             CHECK(list->n_children == 1 && list->null_count == 1 && offsets[0] == 0 && offsets[1] == 2 &&
                   offsets[2] == 2 && offsets[3] == 2) &&
             CHECK(list->children[0]->length == 2 && list->children[0]->null_count == 1 &&
                   !memcmp(list->children[0]->buffers[2], "key", 3));
    }
    if (schema.release) schema.release(&schema);
    if (batch.release) batch.release(&batch);
    duckdb_destroy_error_data(&error);
    return ok;
}

static bool export_batch(duckdb_result *r) {
    duckdb_arrow_options options = duckdb_result_get_arrow_options(r);
    const char *names[5];
    duckdb_logical_type types[5];
    for (idx_t i = 0; i < 5; ++i) {
        names[i] = duckdb_column_name(r, i);
        types[i] = duckdb_column_logical_type(r, i);
    }
    struct ArrowSchema schema = {0};
    struct ArrowArray batch = {0};
    duckdb_error_data error = duckdb_to_arrow_schema(options, types, names, 5, &schema);
    for (idx_t i = 0; i < 5; ++i) duckdb_destroy_logical_type(&types[i]);
    duckdb_data_chunk chunk = duckdb_fetch_chunk(*r);
    if (!error && chunk) error = duckdb_data_chunk_to_arrow(options, chunk, &batch);
    duckdb_destroy_data_chunk(&chunk);
    duckdb_destroy_arrow_options(&options);
    duckdb_destroy_result(r);
    // Rust clients import the batch after the DuckDB chunk has been freed.
    bool ok = CHECK(!error && schema.release && schema.n_children == 5 && batch.release && batch.n_children == 5) &&
              CHECK(batch.length == 3 && !strcmp(schema.format, "+s") && !strcmp(schema.children[0]->name, "qty")) &&
              CHECK(!strcmp(schema.children[0]->format, "i") && !strcmp(schema.children[1]->format, "u")) &&
              CHECK(!strcmp(schema.children[2]->format, "b")) && CHECK(!strcmp(schema.children[3]->format, "d:7,2")) &&
              CHECK(!strcmp(schema.children[4]->format, "z"));
    if (ok) {
        struct ArrowArray **cols = batch.children;
        const int32_t *offsets = cols[1]->buffers[1];
        const duckdb_hugeint *decimals = cols[3]->buffers[1];
        ok = CHECK(((const int32_t *)cols[0]->buffers[1])[2] == 2) && CHECK(cols[1]->null_count == 1) &&
             CHECK((*(const uint8_t *)cols[1]->buffers[0] & 7) == 5) &&
             CHECK(offsets[0] == 0 && offsets[1] == 4 && offsets[2] == 4 && offsets[3] == 8) &&
             CHECK(!memcmp(cols[1]->buffers[2], "testtest", 8)) && CHECK((*(const uint8_t *)cols[2]->buffers[1] & 7) == 2) &&
             CHECK(decimals[0].upper == -1 && decimals[0].lower == (uint64_t)-1234) &&
             CHECK(!memcmp(cols[4]->buffers[2], "\0\xff\0\xff\0\xff", 6));
    }
    if (schema.release) schema.release(&schema);
    if (batch.release) batch.release(&batch);
    if (error) fprintf(stderr, "Arrow export: %s\n", duckdb_error_data_message(error));
    duckdb_destroy_error_data(&error);
    return ok && !batch.release && !schema.release;
}

static bool prepared(duckdb_connection con) {
    duckdb_prepared_statement p = NULL;
    bool ok = duckdb_prepare(con, "select * from query_missing_table", &p) == DuckDBError &&
              duckdb_prepare_error(p) && *duckdb_prepare_error(p);
    duckdb_destroy_prepare(&p);
    duckdb_extracted_statements statements = NULL;
    const char *sql = "select i::integer as qty, case when i=1 then null else 'test' end as label,"
                      " i=1 as flag, -12.34::decimal(7,2) as amount, unhex('00ff') as payload from range(3) t(i)";
    if (duckdb_extract_statements(con, sql, &statements) != 1) {
        fprintf(stderr, "extraction: %s\n", duckdb_extract_statements_error(statements));
        duckdb_destroy_extracted(&statements);
        return false;
    }
    ok = CHECK(ok) && CHECK(duckdb_prepare_extracted_statement(con, statements, 0, &p) == DuckDBSuccess);
    duckdb_destroy_extracted(&statements);
    const char *name = duckdb_prepared_statement_column_name(p, 0);
    ok = ok && CHECK(!duckdb_prepare_error(p)) && CHECK(duckdb_prepared_statement_type(p) == DUCKDB_STATEMENT_TYPE_SELECT) &&
         CHECK(duckdb_prepared_statement_column_count(p) == 5 && name && !strcmp(name, "qty")) &&
         CHECK(duckdb_prepared_statement_column_type(p, 0) == DUCKDB_TYPE_INTEGER && duckdb_nparams(p) == 0) &&
         CHECK(duckdb_clear_bindings(p) == DuckDBSuccess) && CHECK(duckdb_execute_prepared(p, NULL) == DuckDBSuccess);
    duckdb_free((void *)name);
    duckdb_result r = {0};
    if (ok) ok = duckdb_execute_prepared(p, &r) == DuckDBSuccess;
    duckdb_destroy_prepare(&p);
    if (!ok) {
        duckdb_destroy_result(&r);
        return false;
    }
    return export_batch(&r);
}

static bool writable(duckdb_connection con) {
    duckdb_extracted_statements x = NULL;
    duckdb_prepared_statement p = NULL;
    duckdb_result r = {0};
    const char *batch = "create temp table v1_writes(i integer, label varchar); -- ; ?\n"
                        "insert into v1_writes values (?, ?), (7, ';?');";
    bool ok = CHECK(duckdb_extract_statements(con, batch, &x) == 2) &&
              CHECK(duckdb_prepare_extracted_statement(con, x, 0, &p) == DuckDBSuccess) &&
              CHECK(duckdb_prepared_statement_type(p) == DUCKDB_STATEMENT_TYPE_CREATE) &&
              CHECK(duckdb_execute_prepared(p, &r) == DuckDBSuccess) &&
              CHECK(duckdb_result_statement_type(r) == DUCKDB_STATEMENT_TYPE_CREATE &&
                    duckdb_result_return_type(r) == DUCKDB_RESULT_TYPE_NOTHING && !duckdb_rows_changed(&r));
    duckdb_destroy_result(&r);
    duckdb_destroy_prepare(&p);
    ok = ok && CHECK(duckdb_prepare_extracted_statement(con, x, 1, &p) == DuckDBSuccess);
    if (!ok && p) fprintf(stderr, "prepare: %s\n", duckdb_prepare_error(p));
    duckdb_destroy_extracted(&x);
    idx_t index = 0;
    const char *name = duckdb_parameter_name(p, 2);
    char label[] = "quoted ';? --";
    ok = ok && CHECK(duckdb_nparams(p) == 2 && name && !strcmp(name, "2")) &&
         CHECK(duckdb_bind_parameter_index(p, &index, "1") == DuckDBSuccess && index == 1) &&
         CHECK(duckdb_bind_int32(p, 3, 1) == DuckDBError && duckdb_prepare_error(p)) &&
         CHECK(duckdb_bind_int32(p, 1, 3) == DuckDBSuccess && duckdb_param_type(p, 1) == DUCKDB_TYPE_INTEGER) &&
         CHECK(duckdb_bind_varchar(p, 2, label) == DuckDBSuccess);
    duckdb_free((void *)name);
    label[0] = 'X';
    ok = ok && CHECK(duckdb_execute_prepared(p, &r) == DuckDBSuccess) &&
         CHECK(duckdb_result_statement_type(r) == DUCKDB_STATEMENT_TYPE_INSERT &&
               duckdb_result_return_type(r) == DUCKDB_RESULT_TYPE_CHANGED_ROWS &&
               duckdb_rows_changed(&r) == 2 && duckdb_value_int64(&r, 0, 0) == 2);
    duckdb_destroy_result(&r);
    ok = ok && CHECK(duckdb_clear_bindings(p) == DuckDBSuccess) &&
         CHECK(duckdb_execute_prepared(p, &r) == DuckDBError && duckdb_result_error(&r));
    duckdb_destroy_result(&r);
    duckdb_value value = duckdb_create_int32(5);
    ok = ok && CHECK(duckdb_bind_value(p, 1, value) == DuckDBSuccess);
    duckdb_destroy_value(&value);
    ok = ok && CHECK(duckdb_bind_null(p, 2) == DuckDBSuccess && duckdb_execute_prepared(p, NULL) == DuckDBSuccess);
    duckdb_destroy_prepare(&p);

    duckdb_appender a = NULL;
    ok = ok && CHECK(duckdb_appender_create(con, NULL, "v1_writes", &a) == DuckDBSuccess);
    duckdb_logical_type t = a ? duckdb_appender_column_type(a, 0) : NULL;
    ok = ok && CHECK(duckdb_appender_column_count(a) == 2 && duckdb_get_type_id(t) == DUCKDB_TYPE_INTEGER) &&
         CHECK(duckdb_append_int32(a, 11) == DuckDBSuccess && duckdb_append_varchar(a, "from appender") == DuckDBSuccess &&
               duckdb_appender_end_row(a) == DuckDBSuccess && duckdb_appender_close(a) == DuckDBSuccess);
    if (a && duckdb_appender_error(a)) fprintf(stderr, "appender: %s\n", duckdb_appender_error(a));
    duckdb_destroy_logical_type(&t);
    if (a) ok = CHECK(duckdb_appender_destroy(&a) == DuckDBSuccess && !a) && ok;
    return ok;
}

static bool register_sql(duckdb_connection con) {
    return CHECK(duckdb_query(con, "begin transaction", NULL) == DuckDBSuccess) &&
           CHECK(duckdb_query(con, "create macro registered_twice(x) as x + x", NULL) == DuckDBSuccess) &&
           CHECK(duckdb_query(con, "commit", NULL) == DuckDBSuccess) &&
           CHECK(duckdb_query(con, "begin", NULL) == DuckDBSuccess) &&
           CHECK(duckdb_query(con, "create or replace macro registered_twice(x) as x - x", NULL) == DuckDBSuccess) &&
           CHECK(duckdb_query(con, "rollback", NULL) == DuckDBSuccess);
}

static bool startup(duckdb_connection con) {
    duckdb_result r;
    // A recoverable query error must not poison registration or the next query.
    bool ok = duckdb_query(con, "select * from query_missing_table", &r) == DuckDBError &&
              duckdb_result_error(&r) && *duckdb_result_error(&r) &&
              duckdb_result_error_type(&r) != DUCKDB_ERROR_INVALID &&
              duckdb_result_return_type(r) == DUCKDB_RESULT_TYPE_INVALID;
    duckdb_destroy_result(&r);
    return CHECK(ok) && CHECK(duckdb_query(con, "select 42", NULL) == DuckDBSuccess) &&
           CHECK(geometry_result(con)) && CHECK(legacy_values(con)) && CHECK(nested_values(con)) && CHECK(export_list(con)) &&
           CHECK(prepared(con)) && CHECK(writable(con)) && CHECK(register_sql(con));
}

static duckdb_database database;

static void total(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    duckdb_connection con = duckdb_scalar_function_get_extra_info(info);
    duckdb_vector sql = duckdb_data_chunk_get_vector(input, 0);
    duckdb_string_t *queries = duckdb_vector_get_data(sql);
    int64_t *totals = duckdb_vector_get_data(output);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(input); ++i) {
        if (!duckdb_validity_row_is_valid(duckdb_vector_get_validity(sql), i)) continue;
        idx_t length = duckdb_string_t_length(queries[i]);
        char *text = duckdb_malloc(length + 1);
        memcpy(text, duckdb_string_t_data(&queries[i]), length);
        text[length] = 0;
        duckdb_result r;
        duckdb_connection fresh = NULL;
        if (!strcmp(text, "copied database")) {
            struct _duckdb_database copied = *database;
            duckdb_free(text);
            if (duckdb_connect(&copied, &fresh) != DuckDBError || fresh) {
                duckdb_disconnect(&fresh);
                duckdb_scalar_function_set_error(info, "accepted a copied database handle");
            }
            return;
        }
        if (duckdb_connect(database, &fresh) != DuckDBSuccess) {
            duckdb_free(text);
            duckdb_scalar_function_set_error(info, "could not connect inside callback");
            return;
        }
        duckdb_state state = duckdb_query(i ? con : fresh, text, &r);
        duckdb_disconnect(&fresh);
        duckdb_free(text);
        if (state != DuckDBSuccess) {
            duckdb_scalar_function_set_error(info, duckdb_result_error(&r));
            duckdb_destroy_result(&r);
            return;
        }
        if (duckdb_result_return_type(r) == DUCKDB_RESULT_TYPE_CHANGED_ROWS) {
            totals[i] = (int64_t)duckdb_rows_changed(&r);
            duckdb_destroy_result(&r);
            continue;
        }
        if (duckdb_column_count(&r) != 1 || duckdb_column_type(&r, 0) != DUCKDB_TYPE_BIGINT ||
            strcmp(duckdb_column_name(&r, 0), "n") || duckdb_column_name(&r, 1) ||
            duckdb_result_return_type(r) != DUCKDB_RESULT_TYPE_QUERY_RESULT ||
            duckdb_result_statement_type(r) != DUCKDB_STATEMENT_TYPE_SELECT ||
            duckdb_rows_changed(&r) || duckdb_result_is_streaming(r)) {
            duckdb_scalar_function_set_error(info, "expected one BIGINT column named n");
            duckdb_destroy_result(&r);
            return;
        }
        totals[i] = 0;
        duckdb_data_chunk chunk;
        while ((chunk = duckdb_fetch_chunk(r))) {
            duckdb_vector v = duckdb_data_chunk_get_vector(chunk, 0);
            int64_t *values = duckdb_vector_get_data(v);
            for (idx_t j = 0; j < duckdb_data_chunk_get_size(chunk); ++j)
                if (duckdb_validity_row_is_valid(duckdb_vector_get_validity(v), j)) totals[i] += values[j];
            duckdb_destroy_data_chunk(&chunk);
        }
        if (duckdb_result_error(&r)) duckdb_scalar_function_set_error(info, duckdb_result_error(&r));
        duckdb_destroy_result(&r);
    }
}

static void close_connection(void *ptr) {
    duckdb_connection con = ptr;
    duckdb_disconnect(&con);
    fprintf(stderr, "v1 SQL close: %d live\n", con != NULL);
}

static void destroy_setting(void *ptr) {
    duckdb_value value = ptr;
    duckdb_destroy_value(&value);
}

static void read_setting(duckdb_init_info info) {
    duckdb_client_context ctx = NULL;
    duckdb_scalar_function_init_get_client_context(info, &ctx);
    duckdb_value value = duckdb_client_context_get_config_option(ctx, "STABLE_LIMIT", NULL);
    duckdb_destroy_client_context(&ctx);
    if (!value) duckdb_scalar_function_init_set_error(info, "missing stable_limit");
    else duckdb_scalar_function_init_set_state(info, value, destroy_setting);
}

static void limit_plus_width(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output) {
    duckdb_value value = duckdb_scalar_function_get_state(info);
    duckdb_logical_type type = duckdb_vector_get_column_type(duckdb_data_chunk_get_vector(input, 0));
    int64_t width = duckdb_get_type_id(type) == DUCKDB_TYPE_FLOAT ? 4 : 8;
    duckdb_destroy_logical_type(&type);
    int64_t *out = duckdb_vector_get_data(output);
    for (idx_t i = 0; i < duckdb_data_chunk_get_size(input); ++i) out[i] = duckdb_get_int64(value) + width;
}

static bool config_and_overloads(duckdb_connection con) {
    duckdb_config_option option = duckdb_create_config_option();
    duckdb_logical_type number = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_value initial = duckdb_create_int32(7);
    duckdb_config_option_set_name(option, "stable_limit");
    duckdb_config_option_set_description(option, "Test limit");
    duckdb_config_option_set_type(option, number);
    duckdb_config_option_set_default_value(option, initial);
    duckdb_destroy_value(&initial);
    bool ok = CHECK(duckdb_register_config_option(con, option) == DuckDBSuccess) &&
              CHECK(duckdb_register_config_option(con, option) == DuckDBError);
    duckdb_config_option_set_name(option, "stable.csv_limit");
    ok = ok && CHECK(duckdb_register_config_option(con, option) == DuckDBSuccess);
    duckdb_destroy_config_option(&option);
    duckdb_client_context ctx = NULL;
    duckdb_connection_get_client_context(con, &ctx);
    duckdb_config_option_scope scope;
    duckdb_value value = duckdb_client_context_get_config_option(ctx, "stable_limit", &scope);
    ok = ok && CHECK(value && duckdb_get_int64(value) == 7 && scope == DUCKDB_CONFIG_OPTION_SCOPE_GLOBAL);
    duckdb_destroy_value(&value);
    value = duckdb_client_context_get_config_option(ctx, "not_a_setting", &scope);
    ok = ok && CHECK(!value && scope == DUCKDB_CONFIG_OPTION_SCOPE_INVALID);
    duckdb_destroy_client_context(&ctx);
    duckdb_scalar_function_set set = duckdb_create_scalar_function_set("stable_limit_plus_width");
    for (int i = 0; i < 2; ++i) {
        duckdb_scalar_function f = duckdb_create_scalar_function();
        duckdb_logical_type type = duckdb_create_logical_type(i ? DUCKDB_TYPE_DOUBLE : DUCKDB_TYPE_FLOAT);
        duckdb_scalar_function_set_name(f, "stable_limit_plus_width");
        duckdb_scalar_function_add_parameter(f, type);
        duckdb_scalar_function_set_return_type(f, number);
        duckdb_scalar_function_set_volatile(f);
        duckdb_scalar_function_set_init(f, read_setting);
        duckdb_scalar_function_set_function(f, limit_plus_width);
        ok = ok && CHECK(duckdb_add_scalar_function_to_set(set, f) == DuckDBSuccess);
        duckdb_destroy_scalar_function(&f);
        duckdb_destroy_logical_type(&type);
    }
    ok = ok && CHECK(duckdb_register_scalar_function_set(con, set) == DuckDBSuccess);
    duckdb_destroy_scalar_function_set(&set);
    duckdb_destroy_logical_type(&number);
    return ok;
}

static const char *registration;
static bool copy_database;

DUCKDB_EXTENSION_ENTRYPOINT(duckdb_connection con, duckdb_extension_info info, struct duckdb_extension_access *access) {
    // Iceblood supplies no private DatabaseWrapper or ClientContext.
    // A package probing the public handle must see that they are absent.
    database = *access->get_database(info);
    if (!CHECK(database && !database->internal_ptr && con && !con->internal_ptr)) {
        access->set_error(info, "opaque handles expose private adapter pointers");
        return false;
    }
    if (copy_database) {
        struct _duckdb_database copied = *database;
        duckdb_connection extra = NULL;
        if (duckdb_connect(&copied, &extra) == DuckDBSuccess) duckdb_disconnect(&extra);
        return false;
    }
    if (registration) {
        duckdb_result result;
        bool ok = duckdb_query(con, registration, &result) == DuckDBSuccess;
        if (!ok) access->set_error(info, duckdb_result_error(&result));
        duckdb_destroy_result(&result);
        return ok;
    }
    if (!startup(con) || !config_and_overloads(con)) {
        access->set_error(info, "nested startup result check failed");
        return false;
    }
    duckdb_connection extra = NULL;
    if (duckdb_connect(database, &extra) != DuckDBSuccess) return false;
    duckdb_scalar_function f = duckdb_create_scalar_function();
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_logical_type number = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_scalar_function_set_name(f, "stable_query_total");
    duckdb_scalar_function_add_parameter(f, text);
    duckdb_scalar_function_set_return_type(f, number);
    duckdb_scalar_function_set_extra_info(f, extra, close_connection);
    duckdb_scalar_function_set_volatile(f);
    duckdb_scalar_function_set_function(f, total);
    bool ok = duckdb_register_scalar_function(con, f) == DuckDBSuccess;
    duckdb_destroy_scalar_function(&f);
    duckdb_destroy_logical_type(&number);
    duckdb_destroy_logical_type(&text);
    return ok;
}

DUCKDB_CAPI_ENTRY_VISIBILITY bool duck_macros_v1_init_c_api(duckdb_extension_info info,
                                                          struct duckdb_extension_access *access) {
    registration = "-- two SQL functions; no native callbacks\n"
                   "create or replace macro v1_filter(xs) as list_filter(xs, lambda v: v is not null);"
                   "create or replace macro v1_total(xs, delta := 2) as list_sum(v1_filter(xs)) + delta;";
    return duck_query_v1_init_c_api(info, access);
}

DUCKDB_CAPI_ENTRY_VISIBILITY bool duck_rollback_v1_init_c_api(duckdb_extension_info info,
                                                            struct duckdb_extension_access *access) {
    registration = "begin; create macro v1_discarded() as 17; rollback";
    return duck_query_v1_init_c_api(info, access);
}

DUCKDB_CAPI_ENTRY_VISIBILITY bool duck_noop_v1_init_c_api(duckdb_extension_info info,
                                                        struct duckdb_extension_access *access) {
    registration = "select 'create macro v1_fake() as 42'";
    return duck_query_v1_init_c_api(info, access);
}

DUCKDB_CAPI_ENTRY_VISIBILITY bool duck_copied_v1_init_c_api(duckdb_extension_info info,
                                                          struct duckdb_extension_access *access) {
    copy_database = true;
    return duck_query_v1_init_c_api(info, access);
}
