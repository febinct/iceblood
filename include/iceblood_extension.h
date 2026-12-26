#ifndef ICEBLOOD_EXTENSION_H
#define ICEBLOOD_EXTENSION_H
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
#define IB_SCALAR 1
#define IB_AGGREGATE 2
#define IB_CALLED_ON_NULL 1
#define IB_VOLATILE 2
#define IB_MAX_ARGS 16
#define IB_ERROR_SIZE 512

typedef struct { const char *data; uint64_t size; } ib_string;
/* Flat values. Every fixed-width value occupies one 64-bit slot (IEEE bits for
   DOUBLE). Strings and blobs use ib_string. valid[i] is 1 for a value, 0 for NULL. */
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
    uint64_t result, flags;
    void *user;
    ib_callback scalar;
    /* Zeroed, 16-byte aligned state. init, update, combine, finalize required.
       combine reads other, leaving it valid. destroy is optional. */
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
/* Startup only. config is an optional argument, empty by default.
   The descriptor, functions and user data remain live until close(user). */
const ib_extension *iceblood_extension_init_v1(uint64_t abi, const char *config, char error[IB_ERROR_SIZE]);
#ifdef __cplusplus
}
#endif
#endif
