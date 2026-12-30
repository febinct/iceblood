# DUCKDB_INCLUDE is DuckDB v2.0.1's src/include. No DuckDB library is linked.
OUT ?= ../../../target/duckv1.so
CFLAGS ?= -O2 -Wall -Wextra
ifeq ($(shell uname -s),Darwin)
SHARED = -dynamiclib
else
SHARED = -shared -ldl
endif

.PHONY: all
all:
	@set -e; \
	mkdir -p "$(dir $(OUT))"; \
	dir=$$(mktemp -d "$(dir $(OUT)).duckv1.XXXXXX"); \
	trap 'rm -f "$$dir/unsupported.inc"; rmdir "$$dir"' EXIT; \
	python3 unsupported.py "$(DUCKDB_INCLUDE)" > "$$dir/unsupported.inc"; \
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -pthread -fPIC -fvisibility=hidden \
	    -I../../../include -I"$$dir" -I"$(DUCKDB_INCLUDE)" \
	    bridge.c files.c config.c replacements.c copy.c query.c prepare.c appender.c arrow.c tables.c vectors.c aggregates.c types.c $(LDFLAGS) $(SHARED) -lm -o "$(OUT)"
