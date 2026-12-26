# Point DUCKDB_INCLUDE at the target DuckDB release's src/include. No libduckdb required.
OUT ?= ../../target/duckdb.so
CFLAGS ?= -O2 -Wall -Wextra
CXXFLAGS ?= -O2 -Wall -Wextra
ifeq ($(shell uname -s),Darwin)
SHARED = -dynamiclib -lc++
else
SHARED = -shared -ldl -lstdc++
endif

.PHONY: all
all:
	@set -e; \
	mkdir -p "$(dir $(OUT))"; \
	dir=$$(mktemp -d "./.build.XXXXXX"); \
	trap 'rm -f "$$dir/unsupported.inc" "$$dir/factory.o"; rmdir "$$dir"' EXIT; \
	python3 unsupported.py "$(DUCKDB_INCLUDE)" > "$$dir/unsupported.inc"; \
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -fPIC -fvisibility=hidden -I"$(DUCKDB_INCLUDE)" -c factory.cpp -o "$$dir/factory.o"; \
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -fPIC -fvisibility=hidden \
	    -I../../include -I"$$dir" -I"$(DUCKDB_INCLUDE)" \
	    bridge.c types.c values.c vectors.c aggregates.c tables.c callbacks.c copy.c config.c files.c arrow.c "$$dir/factory.o" $(LDFLAGS) $(SHARED) -o "$(OUT)"
