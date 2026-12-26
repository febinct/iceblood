// Optional conformance probe. Only this test consumes the upstream declarations.
// Compile with -fno-access-control -Wno-invalid-offsetof and IB_DUCKDB_PATCH=0 or 1.
#include "../../extensions/duckdb/cpp/registration.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/logical_type_info.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include <cstdio>
#include <cstring>

using namespace duckdb;
namespace abi_layout = ibcpp::layout;
static_assert(IB_DUCKDB_PATCH == 0 || IB_DUCKDB_PATCH == 1);
constexpr bool patch = IB_DUCKDB_PATCH == 1;

#define SIZE(T, n) static_assert(sizeof(T) == (n), #T)
#define FIELD(T, f, n) static_assert(offsetof(T, f) == (n), #T "::" #f)

SIZE(Identifier, 32);
FIELD(Identifier, value, 0);
SIZE(vector<Identifier>, 24);
SIZE(shared_ptr<const ScalarFunction>, 16);
FIELD(shared_ptr<const ScalarFunction>, internal, 0);
FIELD(CreateInfo, type, abi_layout::catalog_type);
FIELD(CreateInfo, qualified_name, abi_layout::name_path);
FIELD(QualifiedName, path, 0);
FIELD(CreateScalarFunctionInfo, functions, abi_layout::function_set);
FIELD(CreateAggregateFunctionInfo, functions, abi_layout::function_set);
FIELD(CreateTableFunctionInfo, functions, abi_layout::function_set);
FIELD(ScalarFunctionSet, functions, abi_layout::overloads);
FIELD(AggregateFunctionSet, functions, abi_layout::overloads);
FIELD(TableFunctionSet, functions, abi_layout::overloads);
static_assert(uint8_t(CatalogType::TABLE_FUNCTION_ENTRY) == abi_layout::table);
static_assert(uint8_t(CatalogType::SCALAR_FUNCTION_ENTRY) == abi_layout::scalar);
static_assert(uint8_t(CatalogType::AGGREGATE_FUNCTION_ENTRY) == abi_layout::aggregate);
static_assert(uint8_t(FunctionParameterKind::POSITIONAL_ONLY) == abi_layout::positional);
static_assert(uint8_t(FunctionParameterKind::STANDARD) == abi_layout::standard);
static_assert(uint8_t(FunctionParameterKind::KEYWORD_ONLY) == abi_layout::keyword);
static_assert(uint8_t(FunctionParameterKind::VAR_KEYWORD) == abi_layout::kwargs);
SIZE(FunctionParameter, abi_layout::parameter_size);
FIELD(FunctionParameter, name, 0);
FIELD(FunctionParameter, type, abi_layout::parameter_type);
FIELD(FunctionParameter, default_value, abi_layout::default_value);
FIELD(FunctionParameter, kind, abi_layout::parameter_kind);
FIELD(FunctionSignature, parameters, 0);
FIELD(FunctionSignature, typed_kwargs, abi_layout::typed_kwargs);
FIELD(TypedKwargs, options, 0);
SIZE(TypedKwarg, abi_layout::option_size);
FIELD(TypedKwarg, name, 0);
FIELD(TypedKwarg, type, abi_layout::option_type);
FIELD(FunctionSignature, return_type, abi_layout::result);
FIELD(ScalarFunction, signature, abi_layout::signature);
FIELD(TableFunction, signature, abi_layout::signature);
FIELD(AggregateFunction, signature, abi_layout::signature);
FIELD(ScalarFunction, properties, abi_layout::properties);
FIELD(AggregateFunction, properties, abi_layout::properties);
FIELD(FunctionProperties, stability, 0);
FIELD(FunctionProperties, null_handling, abi_layout::null_handling);

FIELD(ExtensionLoader, db, 0);
FIELD(DatabaseInstance, db_manager, patch ? 1712 : 1656);
FIELD(AttachedDatabase, catalog, 392);
FIELD(ScalarFunctionCatalogEntry, functions, 384);
FIELD(CatalogEntry, tags, 160);
FIELD(DBConfig, user_settings, patch ? 1272 : 1216);
static_assert(AutoinstallKnownExtensionsSetting::SettingIndex == 16);
static_assert(AutoloadKnownExtensionsSetting::SettingIndex == 17);
SIZE(CatalogTransaction, 40);
SIZE(ClientContext, patch ? 856 : 832);
FIELD(ClientContext, db, 16);
FIELD(ClientContext, registered_state, patch ? 80 : 56);
FIELD(ExpressionExecutor, context, 32);
FIELD(BoundFunctionExpression, function, 72);
FIELD(BoundFunctionExpression, bind_info, 496);
FIELD(ExecuteFunctionState, local_state, 176);

SIZE(LogicalType, 8);
FIELD(LogicalType, type_info_, 0);
SIZE(LogicalTypeInfo, 56);
FIELD(LogicalTypeInfo, type, 8);
FIELD(LogicalTypeInfo, id, 9);
FIELD(LogicalTypeInfo, physical_type, 10);
FIELD(LogicalTypeInfo, immortal, 11);
FIELD(LogicalTypeInfo, ref_count, 12);
FIELD(LogicalTypeInfo, alias, 16);
FIELD(LogicalTypeInfo, extension_info, 48);
FIELD(DecimalTypeInfo, width, 56);
FIELD(DecimalTypeInfo, scale, 57);
FIELD(ListTypeInfo, child_type, 56);
FIELD(StructTypeInfo, child_types, 56);
SIZE(child_list_t<LogicalType>::value_type, 40);
SIZE(Value, 48);
FIELD(Value, type_, 0);
FIELD(Value, is_null, 8);
FIELD(Value, value_, 16);
FIELD(Value, value_info_, 32);

SIZE(DataChunk, 64);
FIELD(DataChunk, count, 24);
SIZE(Vector, 24);
FIELD(Vector, buffer, 8);
SIZE(VectorBuffer, 56);
FIELD(VectorBuffer, vector_type, 24);
FIELD(VectorBuffer, buffer_type, 25);
FIELD(VectorBuffer, auxiliary_data, 32);
FIELD(VectorBuffer, v_size, 48);
SIZE(ValidityMask, 32);
FIELD(StandardVectorBuffer, validity, 56);
FIELD(StandardVectorBuffer, data_ptr, 88);
FIELD(StandardVectorBuffer, capacity, 104);
FIELD(VectorStringBuffer, heap, 136);
FIELD(VectorListBuffer, child, 136);
FIELD(VectorStructBuffer, children, 88);
SIZE(UnifiedVectorFormat, 88);
FIELD(UnifiedVectorFormat, physical_type, 80);

SIZE(ScalarFunction, 376);
FIELD(ScalarFunction, callbacks, 184);
FIELD(ScalarFunction, function_info, 336);
FIELD(ScalarFunctionCallbacks, function, 0);
FIELD(ScalarFunctionCallbacks, resolve_types, 40);
FIELD(ScalarFunctionCallbacks, bind, 48);
FIELD(ScalarFunctionCallbacks, init_local_state, 56);
FIELD(ScalarFunctionCallbacks, bind_expression, 80);
SIZE(BoundScalarFunction, 400);
FIELD(BoundScalarFunction, callbacks, 8);
FIELD(BoundScalarFunction, function_info, 160);
FIELD(BoundScalarFunction, qualified_name, 200);
FIELD(BoundScalarFunction, arguments, 288);
FIELD(BoundScalarFunction, return_type, 344);
FIELD(BoundScalarFunction, definition, 352);
FIELD(BoundScalarFunction, logical_arguments, 368);
SIZE(BindScalarFunctionInput, 48);

SIZE(AggregateFunction, 392);
FIELD(AggregateFunction, callbacks, 192);
FIELD(AggregateFunction, function_info, 376);
FIELD(AggregateFunctionCallbacks, state_size, 0);
FIELD(AggregateFunctionCallbacks, initialize, 8);
FIELD(AggregateFunctionCallbacks, update, 16);
FIELD(AggregateFunctionCallbacks, combine, 24);
FIELD(AggregateFunctionCallbacks, finalize, 32);
FIELD(AggregateFunctionCallbacks, bind, 80);
FIELD(AggregateFunctionCallbacks, destructor, 96);
SIZE(BoundAggregateFunction, 416);
FIELD(BoundAggregateFunction, properties, 0);
FIELD(BoundAggregateFunction, callbacks, 16);
FIELD(BoundAggregateFunction, function_info, 200);
FIELD(BoundAggregateFunction, qualified_name, 216);
FIELD(BoundAggregateFunction, arguments, 304);
FIELD(BoundAggregateFunction, positional_arguments, 328);
FIELD(BoundAggregateFunction, named_arguments, 336);
FIELD(BoundAggregateFunction, return_type, 360);
FIELD(BoundAggregateFunction, definition, 368);
FIELD(BoundAggregateFunction, logical_arguments, 384);
FIELD(BoundAggregateFunction, logical_return_type, 408);
SIZE(AggregateInputData, 48);
FIELD(AggregateInputData, function, 0);
FIELD(AggregateInputData, bind_data, 8);
FIELD(AggregateInputData, allocator, 16);
FIELD(AggregateInputData, combine_type, 24);
FIELD(AggregateInputData, clustered, 32);
FIELD(AggregateInputData, combine_multiplicities, 40);
SIZE(AggregateFinalizeInputData, 64);
FIELD(AggregateFinalizeInputData, local_state, 48);
FIELD(AggregateFinalizeInputData, owned_state, 56);
SIZE(ArenaAllocator, 72);
FIELD(ArenaAllocator, head, 16);
FIELD(ArenaAllocator, arena_allocator, 32);
FIELD(ArenaAllocator, allocated_size, 64);
SIZE(ArenaChunk, 56);

SIZE(TableFunction, 496);
FIELD(TableFunction, bind, 176);
FIELD(TableFunction, init_global, 200);
FIELD(TableFunction, init_local, 208);
FIELD(TableFunction, function, 216);
FIELD(TableFunction, function_info, 464);
SIZE(BoundTableFunction, 488);
FIELD(BoundTableFunction, qualified_name, 320);
FIELD(BoundTableFunction, arguments, 408);
FIELD(BoundTableFunction, definition, 472);
SIZE(TableFunctionBindInput, 80);
SIZE(TableFunctionInitInput, 112);
FIELD(TableFunctionInitInput, column_indexes, 32);
SIZE(TableFunctionInput, 80);
FIELD(TableFunctionInput, async_result, 24);
FIELD(TableFunctionInput, results_execution_mode, 64);
SIZE(TableFunctionRef, 144);
SIZE(ColumnIndex, 88);

// The GNU member pointer stores the vtable offset in bytes. The virtual
// discriminator occupies a low bit (of the adjustment word on AArch64).
template <class T> bool slot(T member, size_t expected, const char *method) {
    uintptr_t words[2];
    static_assert(sizeof(member) == sizeof words);
    std::memcpy(words, &member, sizeof words);
    if (words[0] / sizeof(void *) == expected) return true;
    std::fprintf(stderr, "%s expected slot %zu, got %zu\n", method, expected, words[0] / sizeof(void *));
    return false;
}

#define SLOT(method, n) slot(&method, n, #method)
int main() {
    return !(SLOT(Catalog::LookupSchema, 9) &&
             SLOT(SchemaCatalogEntry::CreateFunction, patch ? 22 : 21) &&
             SLOT(SchemaCatalogEntry::CreateTableFunction, patch ? 26 : 25) &&
             SLOT(SchemaCatalogEntry::LookupEntry, patch ? 32 : 31) &&
             SLOT(VectorBuffer::GetData, 2) &&
             SLOT(VectorBuffer::Capacity, 3) &&
             SLOT(VectorBuffer::SetVectorSize, 7) &&
             SLOT(VectorBuffer::GetValue, 14) &&
             SLOT(VectorBuffer::SetValue, 15) &&
             SLOT(VectorBuffer::ToUnifiedFormat, 19));
}
