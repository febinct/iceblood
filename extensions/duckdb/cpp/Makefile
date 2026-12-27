# The two artifacts must be installed together. Only the optional layout
# probe reads upstream headers. Neither executable links the DuckDB runtime.
ROOT := ../../..
OUT ?= $(ROOT)/target
OBJ ?= $(OUT)/duckcpp-build
CXXFLAGS ?= -O2 -Wall -Wextra
FLAGS = $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -fPIC -fvisibility=hidden -fno-strict-aliasing -I$(ROOT)/include -I.. -I. -I$(OBJ)
BACKEND = $(addprefix $(OBJ)/,module.o loader.o catalog.o registration.o context.o types.o \
    vectors.o scalar.o aggregates.o tables.o constants.o engine_services.o config_services.o client_services.o \
    filesystem.o file_io.o paths.o glob.o transactions.o loaded.o aliases.o connection.o casts.o http.o parser.o resources.o settings.o csv.o \
    hooks.o logging.o secrets.o macros.o storage.o planning.o syntax.o variant.o copy.o pragma.o replacement.o custom_cast.o)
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
$(OBJ)/builtins.inc: builtins.awk $(addprefix $(ENGINE)/,function_names.blood suggest.blood extensions.blood \
    functions.blood numbers.blood file_views.blood catalog_views.blood macros.blood bind_expr.blood \
    statistics.blood mixes.blood vectors.blood) $(ROOT)/pkg/sql/made_types.blood
	mkdir -p "$(@D)"
	awk -f $^ > "$@"

$(OBJ)/test-%: $(TESTS)/cpp_%.cpp $(BACKEND) $(OBJ)/wire.o
	$(CXX) $(FLAGS) $^ $(LDFLAGS) -ldl -pthread -o "$@"

UNITS = ucast ucopy ulogs umacro utypes settings registration parser resources types context wire aggregates vectors catalog constants filesystem services glob transactions loaded aliases
check: all $(OBJ)/test-http $(addprefix $(OBJ)/test-,$(UNITS))
	@set -e; for test in $(UNITS); do "$(OBJ)/test-$$test"; done
	python3 -B $(TESTS)/cpp_http.py "$(OBJ)/test-http"
	python3 -B $(TESTS)/check_cpp.py "$(ICEBLOOD)" "$(OUT)/duckcpp.so"
	python3 -B $(TESTS)/cpp_usecrets.py "$(ICEBLOOD)" "$(OUT)/duckcpp.so"
	python3 -B $(TESTS)/cpp_ustorage.py "$(ICEBLOOD)" "$(OUT)/duckcpp.so"
	python3 -B $(TESTS)/cpp_uparse.py "$(ICEBLOOD)" "$(OUT)/duckcpp.so"

layout:
	mkdir -p "$(OBJ)"
	$(CXX) -std=c++17 -fno-access-control -Wno-invalid-offsetof -DIB_DUCKDB_PATCH=$(PATCH) -I"$(DUCKDB_INCLUDE)" -I"$(DUCKDB_INCLUDE)/../../third_party/utf8proc/include" $(TESTS)/cpp_layout.cpp -o "$(OBJ)/layout"
	$(OBJ)/layout

-include $(wildcard $(OBJ)/*.d)
