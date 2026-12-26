# The two artifacts must be installed together. Only the optional layout
# probe reads upstream headers. Neither executable links the DuckDB runtime.
ROOT := ../../..
OUT ?= $(ROOT)/target
OBJ ?= $(OUT)/duckcpp-build
CXXFLAGS ?= -O2 -Wall -Wextra
FLAGS = $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -fPIC -fvisibility=hidden -fno-strict-aliasing -I$(ROOT)/include -I.. -I. -I$(OBJ)
BACKEND = $(addprefix $(OBJ)/,module.o loader.o catalog.o registration.o context.o types.o \
    vectors.o scalar.o aggregates.o tables.o constants.o engine_services.o config_services.o client_services.o \
    filesystem.o file_io.o paths.o glob.o transactions.o loaded.o aliases.o connection.o)
TESTS = $(ROOT)/tests/extensions
ENGINE = $(ROOT)/pkg/engine
.PHONY: all check layout
all: $(OUT)/duckcpp.so $(OUT)/duckcpp-worker

$(OUT)/duckcpp.so: $(OBJ)/proxy.o $(OBJ)/wire.o
	mkdir -p "$(@D)"
	$(CXX) -shared $(LDFLAGS) $^ -ldl -pthread -o "$@"

$(OUT)/duckcpp-worker: $(OBJ)/worker.o $(OBJ)/wire.o $(BACKEND)
	mkdir -p "$(@D)"
	$(CXX) $(LDFLAGS) -Wl,--export-dynamic $^ -ldl -pthread -o "$@"

$(OBJ)/%.o: %.cpp
	mkdir -p "$(@D)"
	$(CXX) $(FLAGS) -MMD -MP -c "$<" -o "$@"

# Do not let an overload of a built-in prevent otherwise usable siblings
# from loading. The engine performs the final conflict check.
$(OBJ)/registration.o: $(OBJ)/builtins.inc
$(OBJ)/builtins.inc: $(ENGINE)/function_names.blood $(ENGINE)/suggest.blood
	mkdir -p "$(@D)"
	sed -nE 's/^priv const (FUNCTION_NAMES|TABLE_FUNCTIONS): str = "([^"]*)"$$/" \2 "/p' $^ > "$@"

$(OBJ)/test-%: $(TESTS)/cpp_%.cpp $(BACKEND) $(OBJ)/wire.o
	$(CXX) $(FLAGS) $^ $(LDFLAGS) -ldl -pthread -o "$@"

UNITS = types context wire aggregates vectors catalog constants filesystem services glob transactions loaded aliases
check: all $(addprefix $(OBJ)/test-,$(UNITS))
	@set -e; for test in $(UNITS); do "$(OBJ)/test-$$test"; done
	python3 -B $(TESTS)/check_cpp.py "$(ICEBLOOD)" "$(OUT)/duckcpp.so"

layout:
	mkdir -p "$(OBJ)"
	$(CXX) -std=c++17 -fno-access-control -Wno-invalid-offsetof -DIB_DUCKDB_PATCH=$(PATCH) -I"$(DUCKDB_INCLUDE)" $(TESTS)/cpp_layout.cpp -o "$(OBJ)/layout"
	$(OBJ)/layout

-include $(wildcard $(OBJ)/*.d)
