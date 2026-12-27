#ifndef IB_DUCKDB_FACTORY_SERVICES_H
#define IB_DUCKDB_FACTORY_SERVICES_H
#include <stdbool.h>

// Only the explicitly selected C++ worker supplies this table. The adapter
// copies it, and may borrow the client only during the synchronous call.
typedef struct {
    void *module;
    void *database;
    void (*transaction)(void *module, void (*visit)(void *client, const void *data), const void *data);
    bool (*registered)(void *module);
} ib_factory_services_v1;

#endif
