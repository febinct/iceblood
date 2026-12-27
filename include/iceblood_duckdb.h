#ifndef ICEBLOOD_DUCKDB_H
#define ICEBLOOD_DUCKDB_H

#include "iceblood_extension.h"

/* Optional import for DuckDB C++ packages, including packages with a
   statically linked Connection. Test the weak symbol before calling it.
   When the symbol is absent use the package's normal DuckDB connection.

   A NULL return means SQL is unavailable in this context. Use the table
   only in initialization or on the thread running a callback. Calls use
   the current Iceblood session and its transaction. Pass generated SELECTs
   to query_plan and describe_plan for single-statement, read-only checks.
   Each result owns its storage until release(owner), including after
   another query. No DuckDB object crosses this interface. */
#ifdef __cplusplus
extern "C"
#endif
__attribute__((weak, visibility("default")))
const ib_host *iceblood_duckdb_host_v1(void);

#endif
