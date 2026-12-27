#ifndef IB_DUCKDB_TYPES_H
#define IB_DUCKDB_TYPES_H

#include "bridge.h"

void ib_duck_types_api(duckdb_ext_api_v2 *api);

/* Logical types and values are independent of their source registry. The
   returned handles are owned. NULL handles and tag zero indicate failure. */
duckdb_v2_logical_type_handle ib_duck_type(const ib_registry *r, uint64_t tag);
uint64_t ib_duck_type_id(ib_registry *r, duckdb_v2_logical_type_handle type);
duckdb_v2_value_handle ib_duck_value(struct logical *type, const ib_vector *arg);
duckdb_v2_value_handle ib_duck_value_copy(duckdb_v2_value_handle value);
DUCKDB_V2_ERROR ib_duck_value_destroy(duckdb_v2_value_handle *value);

/* Write one slot to a matching vector, or a typed NULL to any vector.
   Strings and nested payloads borrow storage until the handle is destroyed. */
bool ib_duck_value_get(duckdb_v2_value_handle value, struct logical *type, ib_vector *out);

/* Internal representations shared by the logical type and value APIs.
   Handle copies retain immutable storage, including children and names. */
#include <stdatomic.h>
typedef duckdb_v2_error_info_handle error_handle;
typedef duckdb_v2_logical_type_handle type_handle;
typedef duckdb_v2_value_handle value_handle;
typedef duckdb_v2_factory_handle factory_handle;

typedef struct logical logical;
typedef struct {
    char *name;
    logical *child;
} member;

struct logical {
    struct _duckdb_v2_logical_type handle;
    atomic_size_t refs;
    uint64_t kind; // native primitive, IB_DECIMAL(p,s), IB_LIST, IB_STRUCT or IB_MAP
    idx_t count, nodes, depth, stride; // nonzero only for ARRAY over an IB_LIST carrier
    member *fields;
    char *alias, *crs;
};

static inline logical *ib_logical(type_handle h) { return h ? h->internal_ptr : NULL; }
static inline bool ib_decimal(uint64_t k) { return (k >> 16) == 1; }
logical *ib_leaf(uint64_t kind);
logical *ib_composite(uint64_t kind, idx_t count, const duckdb_v2_identifier_t *names, logical *const *children);
logical *ib_retain(logical *type);
void ib_release(logical *type);
bool ib_same_storage(const logical *a, const logical *b);
bool ib_same_type(const logical *a, const logical *b);
DUCKDB_V2_ERROR ib_value_type(value_handle h, type_handle *out, error_handle *err);
logical *ib_type_payload(value_handle v);
logical *ib_alias(logical *base, const duckdb_v2_str *name);
logical *ib_lookup_alias(factory_handle factory, const duckdb_v2_str *name);
const ib_registry *ib_input_types(ib_duck_function *fn, const ib_call *call, ib_registry *view);
logical *ib_argument(ib_duck_function *fn, const ib_registry *types, idx_t index, const ib_vector *arg);
bool ib_varchar_param(value_handle v, duckdb_v2_str *out);
bool ib_array_param(value_handle v, idx_t *out);
bool ib_decimal_param(value_handle v, uint8_t *out);
void ib_duck_values_api(duckdb_ext_api_v2 *api);

#endif
