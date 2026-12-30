#ifndef ICEBLOOD_EXTENSION_H
#define ICEBLOOD_EXTENSION_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define IB_ABI_V1 1
#define IB_BOOL 1
#define IB_BIGINT 2
#define IB_DOUBLE 3
#define IB_VARCHAR 4
#define IB_INTEGER 5
#define IB_UBIGINT 6
#define IB_BLOB 7
#define IB_TINYINT 8
#define IB_SMALLINT 9
#define IB_UTINYINT 10
#define IB_USMALLINT 11
#define IB_UINTEGER 12
#define IB_FLOAT 13
#define IB_DATE 14
#define IB_TIME 15
#define IB_TIMESTAMP 16
#define IB_TIMESTAMPTZ 17
#define IB_TIMESTAMP_NS 18
#define IB_TIMESTAMPTZ_NS 19
#define IB_UUID 20
#define IB_HUGEINT 21
#define IB_UHUGEINT 22
#define IB_INTERVAL 23
#define IB_LIST 24
#define IB_STRUCT 25
#define IB_MAP 26
/* Polymorphic input, or an IB_RESOLVE_SCALAR result. Vectors carry concrete types. */
#define IB_ANY 27
#define IB_JSON 28
/* Shape kinds. Each has one BLOB field named by its CRS ("" if unknown).
   Flat values are ISO WKB in ib_string, nested values are length-prefixed. */
#define IB_GEOMETRY 29
#define IB_GEOGRAPHY 30
#define IB_UNION 31
#define IB_TIMESTAMP_S 32
#define IB_TIMESTAMP_MS 33
/* Input wildcards constrained to a particular outer shape. Each occurrence
   (including each variadic argument) receives its own concrete nested tag. */
#define IB_ANY_LIST 34
#define IB_ANY_MAP 35
#define IB_ANY_STRUCT 36
/* Constant VARCHAR input. The callback receives IB_VARCHAR. */
#define IB_STRING_LITERAL 37
/* DECIMAL with precision and scale supplied by the concrete input. */
#define IB_ANY_DECIMAL 38
#define IB_TIME_TZ 39
#define IB_TIME_NS 40
#define IB_BIT 41
#define IB_BIGNUM 42
#define IB_ANY_UNION 43
/* Declaration only. A lambda expression never occupies a vector slot. */
#define IB_LAMBDA 44
/* An ANY overload with a custom implicit cast cost. Cost 5 is IB_ANY.
   These are declaration tags only. Vectors always use concrete tags. */
#define IB_ANY_COST_BASE UINT64_C(0x4000)
#define IB_ANY_COST_MAX UINT64_C(0x3fff)
static inline bool ib_any_parameter(uint64_t tag) {
    if (tag >= IB_ANY_COST_BASE && tag <= IB_ANY_COST_BASE + IB_ANY_COST_MAX) return true;
    return tag == IB_ANY || tag == IB_ANY_LIST || tag == IB_ANY_MAP || tag == IB_ANY_STRUCT ||
           tag == IB_STRING_LITERAL || tag == IB_ANY_DECIMAL || tag == IB_ANY_UNION;
}
/* Descriptor initializers require a constant expression. For a computed
   index, use ib_nested_type_id so the expression is evaluated once. */
#define IB_NESTED(index) ((uint64_t)(index) < 1024 ? UINT64_C(0x20000) + (uint64_t)(index) : UINT64_C(0))
static inline uint64_t ib_nested_type_id(uint64_t index) { return IB_NESTED(index); }
/* 1 <= precision <= 38 and 0 <= scale <= precision. */
#define IB_DECIMAL(precision, scale) \
    ((uint64_t)(precision) >= 1 && (uint64_t)(precision) <= 38 && (uint64_t)(scale) <= (uint64_t)(precision) \
         ? (UINT64_C(0x10000) | ((uint64_t)(precision) << 8) | (uint64_t)(scale)) : UINT64_C(0))
#define IB_SCALAR 1
#define IB_AGGREGATE 2
#define IB_TABLE 3
/* One dispatcher per module. The scalar callback receives one VARCHAR
   table name and writes a nullable VARCHAR table function call. Try the
   registered scans in order. No state. Optional IB_REPLACEMENT_PATH. */
#define IB_REPLACEMENT 4
#define IB_COPY 5
/* IB_SETTING is a one-row scalar callback with BIGINT operation and nullable
   VARCHAR input. Read = 0, set = 4, reset = 8. Add 1 for SESSION or 2 for
   GLOBAL to a set/reset operation. A NULL input to SET sets SQL NULL.
   Store the declared type in flags >> 16. The VARCHAR reply starts with
   three bytes: effective type (0 for unset, 24 for the declared nested
   type), validity, and session override. The remaining bytes are the value
   as UTF-8. Op 12 returns just the description or NULL for a hidden option. */
#define IB_SETTING 6
#define IB_SETTING_GLOBAL 512
/* Private host callbacks, never exposed by name in scalar SQL. A hook
   takes one row of three non-null VARCHARs (action, key, payload) and
   returns a nullable VARCHAR. NULL declines the request. Casts take
   a single vector and return the registered result type. Name them
   cast_<source alias hex>_<target alias hex>_<implicit cost plus one>.
   Omit alias bytes for unaliased types and JSON. A zero cost field
   permits only explicit conversions. */
#define IB_HOOK 7
#define IB_CAST 8
#define IB_TRY_CAST 9
/* Scalar or aggregate. user points to ib_table_with_options and the
   extended call carries a presence mask after its shape table. */
#define IB_PARAMETERS 1024
/* Repeat the final positional slot zero or more times, before
   named-only arguments. Also accepted on dynamic tables. */
#define IB_VARIADIC 2048
/* IB_REPLACEMENT only. NUL-separated identifiers in, optionally
   an alias followed by NUL before the returned table function call. */
#define IB_REPLACEMENT_PATH 4096
/* A SQL function or macro hook opts in to module-qualified names on
   conflicts with built-ins. Functions may also specify schema.name. */
#define IB_QUALIFY_ON_CONFLICT (UINT64_C(1) << 20)
/* Index plus one of the dynamic table's query parameter. The host
   supplies the SQL of a single read-only query in its VARCHAR slot. */
#define IB_TABLE_INPUT_SHIFT 24
#define IB_TABLE_INPUT_MASK (UINT64_C(8191) << IB_TABLE_INPUT_SHIFT)
/* IB_SCALAR with a fixed signature, IB_RESOLVE_SCALAR, IB_CONSTANT_ARGUMENTS
   and IB_CALLED_ON_NULL. The resolver must confirm the declared result.
   OVER is required. Each call gets a complete partition in window order,
   including NULLs. The window frame does not restrict these functions. */
#define IB_WINDOW (UINT64_C(1) << 37)
/* Dynamic table init only. other points to ib_scan_input instead of a
   standalone presence mask. The host rechecks all predicates. Each optional
   conjunct is "ordinal:hex_name:type:op:value\n" in schema order numbering
   from zero. op is eq/ne/lt/gt/le/ge, or null/valid with an empty value.
   value is the vector word printed as signed decimal, or x followed by hex UTF-8
   for VARCHAR. All filter storage is borrowed until init returns. */
#define IB_SCAN_FILTERS (UINT64_C(1) << 38)
/* Type aliases on a function signature. Append :<result>:<arg0>:... to
   the name, with UTF-8 names encoded in hex. An empty field denotes no
   alias. Lists of aliases use the SQL [] suffix. Vector tags keep their
   storage types. In a dynamic result schema only, an aliased column has
   IB_ALIASED_FIELD on its tag and <hex alias>: prefixed to its name. */
#define IB_TYPE_ALIASES UINT64_C(65536)
#define IB_ALIASED_FIELD (UINT64_C(1) << 63)
#define IB_CALLED_ON_NULL 1
#define IB_VOLATILE 2
/* A scalar or aggregate can request the argument names and result alias
   during binding. A scalar also receives them on execution. */
#define IB_EXPRESSION_NAMES 8192
#define IB_ORDERED 16384
#define IB_STATEMENT_STABLE 32768
/* Allow positional expressions to supply implicit keyword names. */
#define IB_CAPTURE_ALIASES 131072
/* SQL, COPY and setting descriptors in a group can identify the
   registering package with an owner: prefix before the function name
   and any type aliases. Keep built-in COPY and setting names unqualified
   and expose conflicting opted-in registrations as owner.name. */
#define IB_REGISTRATION_OWNER 4
/* Independent invocations may overlap. Synchronize any shared data. */
#define IB_PARALLEL 8
/* IB_TABLE only. The result schema depends on constant arguments. */
#define IB_DYNAMIC_SCHEMA 16
/* IB_SCALAR and aggregate init. call.other points to a const uint64_t mask for this
   invocation. Bit i means argument i is a bound constant (possibly NULL).
   A clear bit makes no promise, even if the vector contains one row. */
#define IB_CONSTANT_ARGUMENTS 32
/* IB_DYNAMIC_SCHEMA only. user points to ib_table_with_options. */
#define IB_TYPED_OPTIONS 64
/* IB_ANY result. A scalar's init or an aggregate's scalar callback writes
   a one-field ib_table_schema to call.out. Its single argument row contains
   typed NULL placeholders for nonconstant expressions. call.other points to
   the constant mask. Aggregate finalize receives the planned result tag and
   the supplemental types in ib_call_with_types. */
#define IB_RESOLVE_SCALAR 128
/* Opt-in scalar resolver. A field named "/" or "//" requests native
   division on the two original operands, in their original order.
   The host binds the operator and handles promotion and execution. */
#define IB_REWRITE_SCALAR 262144
/* Host list kernels. Select one operation in this two-bit field on an
   IB_SCALAR with no callbacks or state. Arguments are IB_ANY_LIST,
   IB_LAMBDA and, for a seeded reduction only, IB_ANY. Result is IB_ANY.
   IB_PARAMETERS may name required positional slots. NULL lists yield
   NULL. The host binds the body with the element, optional 1-based
   index and captures. Reductions prepend the accumulator. */
#define IB_LAMBDA_TRANSFORM (UINT64_C(1) << 22)
#define IB_LAMBDA_FILTER (UINT64_C(2) << 22)
#define IB_LAMBDA_REDUCE (UINT64_C(3) << 22)
#define IB_LAMBDA_MASK (UINT64_C(3) << 22)
/* Scalar or aggregate. Accept independently collated text arguments
   and return uncollated text. Bytes are passed unchanged. */
#define IB_IGNORE_COLLATION 256
#define IB_MAX_ARGS 64
#define IB_MAX_DYNAMIC_ARGS 64
/* Opt into ib_wide_parameters and ib_call_with_arguments. Slots 0..63
   keep their original masks. Both tails begin at slot 64 and contain
   exactly argc - 64 bytes for wider signatures, otherwise NULL. */
#define IB_WIDE_ARGS (UINT64_C(1) << 21)
#define IB_MAX_WIDE_ARGS 4096
#define IB_OPTIONAL 1
#define IB_OPTION 2
#define IB_SUPPLIED 1
#define IB_LITERAL 2
#define IB_ERROR_SIZE 512

typedef struct { const char *data; uint64_t size; } ib_string;
typedef struct { uint64_t present; ib_string filters; } ib_scan_input;
typedef struct { uint64_t lo, hi; } ib_wide;
typedef struct { int64_t micros; int32_t days, months; } ib_interval;
typedef struct { const char *name; uint64_t type; } ib_field;
typedef struct { const ib_field *columns; void *user; } ib_table;
/* Flat values. valid[i] is 1 for a value, 0 for NULL. Each slot is 64 bits
   unless listed below. Sign-extend signed integers and zero-extend unsigned.
   FLOAT and DOUBLE use double slots. DATE is days from 1970-01-01. TIME is
   microseconds from midnight. Timestamps count microseconds from the epoch
   or nanoseconds for _NS. _S and _MS are whole seconds and milliseconds
   stored in microseconds. Infinities are +/-INT64_MAX. TIMESTAMPTZ uses UTC.
   TIME_NS counts nanoseconds since midnight. For TIME_TZ use local
   microseconds u and seconds east of UTC z (-57599..57599), encoded as
   (u - z * 1000000 + 100000000000) * 131072 + (57599 - z).
   VARCHAR, BLOB, UUID, BIT and BIGNUM use ib_string. UUID is 16 bytes in
   RFC order. BIT is a nonempty string of ASCII 0 and 1. BIGNUM is the
   minimal big-endian magnitude with a three-byte big-endian length whose
   high bit is set. Negative values invert all bytes, including the length.
   HUGEINT, UHUGEINT and unscaled DECIMAL use ib_wide, signed values in
   two's complement. INTERVAL uses ib_interval. */
typedef struct { uint64_t type; void *data; uint8_t *valid; } ib_vector;
/* Each callback returns 1 on success or 0 with a NUL-terminated error.
   Pointers are borrowed for this call. Output strings live through return,
   until the next call on this thread. */
typedef struct {
    uint64_t count, argc;
    const ib_vector *args;
    ib_vector *out;
    void *state;
    const void *other;
    void *user;
    char *error;
    /* Optional. The host calls release(owner) after copying output, even on error. */
    void (*release)(void *);
    void *owner;
} ib_call;
typedef int32_t (*ib_callback)(ib_call *);
typedef struct {
    const char *name;
    uint64_t kind, argc;
    const uint64_t *args;
    /* For IB_TABLE without IB_DYNAMIC_SCHEMA, result is the number of output columns (1..1024),
       user points to an ib_table, and callbacks receive ib_table.user.
       init reads a single row of arguments, including NULLs. Each update
       gets out[result] and count = capacity. Set count to the number of
       rows written, zero for EOF. destroy runs once after successful init,
       including early termination. Leave scalar, combine and finalize NULL. */
    uint64_t result, flags;
    void *user;
    ib_callback scalar;
    /* Zeroed, 16-byte aligned state. Tables require init, update and destroy.
       Aggregates require init, update, combine and finalize. Their destroy
       is optional. combine reads other, leaving it valid. */
    uint64_t state_size;
    ib_callback init, update, combine, finalize, destroy;
} ib_function;
typedef struct {
    uint64_t abi, size;
    const char *name, *version;
    uint64_t count;
    const ib_function *functions;
    void *user;
    void (*close)(void *);
} ib_extension;
/* Optional descriptor suffix. Set base.size = sizeof(ib_extension_with_types)
   and return &base. Scalar, aggregate and table signatures refer to entries
   in types by IB_NESTED(zero_based_index). IB_LIST has one element field,
   IB_MAP has key and value fields, IB_STRUCT has named fields in order.
   IB_UNION starts with {"", IB_UTINYINT} followed by 1..255 named members.
   Struct and union names are significant. References must be acyclic. */
typedef struct {
    uint64_t kind, count;
    const ib_field *fields;
} ib_nested_type;
typedef struct {
    ib_extension base;
    uint64_t type_count;
    const ib_nested_type *types;
} ib_extension_with_types;

/* For IB_RESOLVE_SCALAR, or any polymorphic input with nonzero argc, the frame
   carries additional argument and result shapes after the module's shape table.
   IB_NESTED(module_type_count + i) refers to types[i] for this call. */
typedef struct {
    ib_call base;
    uint64_t type_count;
    const ib_nested_type *types;
    /* IB_PARAMETERS only. Bit i means the caller supplied slot i. */
    uint64_t present;
} ib_call_with_types;

/* IB_EXPRESSION_NAMES only. Entries 0..argc-1 name expressions in slot
   order. Entry argc is the alias of the call. Empty strings denote omitted
   names. The array and UTF-8 strings are borrowed for this invocation. */
typedef struct {
    ib_call_with_types base;
    const char *const *expressions;
} ib_call_with_names;

typedef struct {
    ib_call_with_names base;
    /* IB_SUPPLIED and IB_LITERAL in expanded call order. */
    const uint8_t *tail;
} ib_call_with_arguments;

/* Nested slots are ib_string. The outer validity byte stays in the vector.
   List and map start with a little-endian uint32_t element or pair count.
   Struct and union fields follow declaration order with no count. A union
   tag is non-NULL and indexes members from zero. All members except the
   selected one must be NULL. The selected one may be NULL. Each child starts
   with byte 0 for NULL, or 1 followed by its packed value. No padding.
   Keys must be non-NULL and unique. See docs/extensions.md for leaf formats. */

/* A dynamic table sets IB_DYNAMIC_SCHEMA, result = 0 and user to an
   ib_dynamic_table. Names is NULL for a wholly positional signature.
   Otherwise it has argc entries. The first `positional` slots accept arguments
   by position, and also by name when the entry is non-NULL. The remaining
   slots accept named arguments only. Bit i of optional permits omitting
   slot i. The bind callback supplies defaults for omitted arguments. All callbacks receive user.

   The scalar callback describes a scan without opening it. Both scalar and
   init receive count = 1, all argument slots (NULL for omitted arguments),
   a const uint64_t presence mask at other (first field of ib_scan_input
   for IB_SCAN_FILTERS init, bit i for argument i), and a
   zeroed ib_table_schema at (ib_table_schema *)out. Fill that schema on
   success. Output type indexes refer to its own types array. The host copies
   it before release, and checks it again at open. The scalar callback has
   no state. As for fixed tables, clean up a failed init yourself. A successful
   init receives one destroy even on a schema mismatch. */
typedef struct {
    uint64_t positional;
    const char *const *names;
    void *user;
    uint64_t optional;
} ib_dynamic_table;

/* Named options accepted by a catch-all parameter. The binder scores
   them as ANY and converts supplied values to their declared types. */
typedef struct { ib_dynamic_table base; uint64_t options; } ib_table_with_options;

typedef struct {
    ib_table_with_options base;
    /* IB_OPTIONAL and IB_OPTION in declaration order. */
    const uint8_t *tail;
    /* Nonzero casts each value of a final IB_ANY **kwargs option to
       this type before packing the supplied keys into a STRUCT. */
    uint64_t keyword_type;
} ib_wide_parameters;

typedef struct {
    uint64_t count;
    const ib_field *columns;
    uint64_t type_count;
    const ib_nested_type *types;
} ib_table_schema;

/* IB_COPY uses the format name, zero argc, result and flags, and init,
   update, finalize and destroy. Only init receives this descriptor through
   other. Options exclude FORMAT and are sorted by name. Each value is a
   single row. All pointers are borrowed for the duration of init.
   COPY TO updates receive count rows and one argument vector per column.
   COPY FROM receives one output vector per column and replaces count
   (capacity) with the rows produced, zero for EOF. Finalize runs after
   success, even for no rows. Destroy runs once after successful init,
   including on failure or cancellation. */
typedef struct {
    const char *path;
    uint64_t from;
    ib_table_schema schema;
    uint64_t option_count;
    const ib_field *options;
    const ib_vector *values;
} ib_copy;

/* Optional SQL services. Check size before accessing each appended field.
   Copy the host table during startup. Writes share the calling transaction.
   Use it only during callbacks, including initialization. The byte length
   excludes the terminator. Zero the result before each call and invoke its
   release function once if set, even on failure. Neither input is retained.
   Catalog writes NUL-separated database names, current first, terminated
   by two NUL bytes. It returns 1 on success, 0 if unavailable, or -1 if the
   names cannot be represented in the supplied buffer. */
typedef struct {
    uint64_t count;
    ib_table_schema schema;
    const ib_vector *columns;
    void (*release)(void *);
    void *owner;
} ib_query_result;
typedef struct {
    uint64_t size;
    void *user;
    int32_t (*query)(void *user, const char *sql, uint64_t length, ib_query_result *result, char error[IB_ERROR_SIZE]);
    int32_t (*catalog)(void *user, char *out, uint64_t capacity);
    /* Bind a single statement without executing it. */
    int32_t (*describe)(void *user, const char *sql, uint64_t length, ib_query_result *result, char error[IB_ERROR_SIZE]);
    /* Parse WKT and return a single BLOB column with one ISO WKB value. */
    int32_t (*geometry)(void *user, const char *wkt, uint64_t length, ib_query_result *result, char error[IB_ERROR_SIZE]);
    /* Parse without binding. One row per statement: sql VARCHAR,
       param_count BIGINT, kind VARCHAR. */
    int32_t (*extract)(void *user, const char *sql, uint64_t length, ib_query_result *result, char error[IB_ERROR_SIZE]);
    /* Bind one row of scalar vectors in parameter order. */
    int32_t (*query_params)(void *user, const char *sql, uint64_t length, uint64_t nparams, const ib_vector *values,
                      ib_query_result *result, char error[IB_ERROR_SIZE]);
    int32_t (*describe_params)(void *user, const char *sql, uint64_t length, uint64_t nparams, const ib_vector *values,
                      ib_query_result *result, char error[IB_ERROR_SIZE]);
    /* A generated plan must contain a single read-only query. */
    int32_t (*query_plan)(void *user, const char *sql, uint64_t length, ib_query_result *result, char error[IB_ERROR_SIZE]);
    int32_t (*describe_plan)(void *user, const char *sql, uint64_t length, ib_query_result *result, char error[IB_ERROR_SIZE]);
} ib_host;
const ib_extension *iceblood_extension_init_host_v1(uint64_t abi, const char *config,
                                                    char error[IB_ERROR_SIZE], const ib_host *host);

/* Startup only. config is an optional argument, empty by default.
   The descriptor, functions and user data remain live until close(user). */
const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]);
#ifdef __cplusplus
}
#endif
#endif
