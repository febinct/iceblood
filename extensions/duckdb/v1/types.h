#ifndef IB_DUCKDB_V1_TYPES_H
#define IB_DUCKDB_V1_TYPES_H

void ib_duck_types_api(duckdb_ext_api_v1 *api);
duckdb_type ib_duck_type_id(duckdb_logical_type type);
duckdb_logical_type ib_duck_type(duckdb_type type);
const char *ib_duck_type_name(duckdb_logical_type type);
char *ib_duck_alias(duckdb_logical_type type);
void ib_duck_set_alias(duckdb_logical_type type, const char *alias);
uint64_t ib_duck_exact_leaf(duckdb_type type);
uint64_t ib_duck_map(duckdb_type type);
bool ib_duck_utf8(const char *s, idx_t n);
bool ib_duck_read_value(duckdb_value value, duckdb_type expected, void *out);
bool ib_duck_is_null(duckdb_value value);

/* Scalar and aggregate signatures use the legacy widened carriers.
   Nested members and tables always preserve the declared width. */
uint64_t ib_duck_tag(ib_registry *registry, duckdb_logical_type type);
uint64_t ib_duck_exact_tag(ib_registry *registry, duckdb_logical_type type);
duckdb_logical_type ib_duck_logical(const ib_registry *registry, uint64_t tag);
duckdb_logical_type ib_duck_query_type(const ib_table_schema *schema, uint64_t tag);
bool ib_duck_query_value(duckdb_logical_type type, const ib_vector *column, idx_t row, duckdb_type to, void *out);
duckdb_logical_type ib_duck_clone_type(duckdb_logical_type type);
/* Retain only frozen vector metadata. Public type handles are mutable. */
duckdb_logical_type ib_duck_retain_type(duckdb_logical_type type);
void ib_duck_destroy_type(duckdb_logical_type *type);
bool ib_duck_equal(duckdb_logical_type a, duckdb_logical_type b);
duckdb_type ib_duck_decimal_storage(duckdb_logical_type type);
duckdb_logical_type ib_duck_entry(duckdb_logical_type map);
duckdb_value ib_duck_value(const ib_registry *registry, const ib_vector *arg, duckdb_type expected);

duckdb_logical_type ib_duck_argument(const ib_call *call, idx_t index);
duckdb_value ib_duck_bound_value(const ib_call *call, idx_t index, bool constant);
duckdb_value ib_duck_cast_value(duckdb_value src, duckdb_logical_type type);
duckdb_value ib_duck_clone_value(duckdb_value src);
void ib_duck_destroy_value(duckdb_value *handle);

/* Borrowed handles. A map has two members and twice as many children as
   entries, alternating keys and values. */
idx_t ib_duck_array_size(duckdb_logical_type type);
idx_t ib_duck_members(duckdb_logical_type type);
duckdb_logical_type ib_duck_member(duckdb_logical_type type, idx_t i);
duckdb_logical_type ib_duck_value_type(duckdb_value value);
idx_t ib_duck_children(duckdb_value value);
duckdb_value ib_duck_child(duckdb_value value, idx_t i);

#endif
