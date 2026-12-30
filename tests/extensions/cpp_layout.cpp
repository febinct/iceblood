// Optional conformance probe. Only this test consumes the upstream declarations.
// Compile with -fno-access-control -Wno-invalid-offsetof and IB_DUCKDB_PATCH=0 or 1.
#include "../../extensions/duckdb/cpp/registration.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/catalog/dependency_manager.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/main/profiler/metrics_manager.hpp"
#include "duckdb/common/tree_renderer.hpp"
#include "duckdb/parser/parsed_data/create_copy_function_info.hpp"
#include "duckdb/common/types/column/column_data_collection_segment.hpp"
#include "duckdb/execution/operator/persistent/physical_batch_copy_to_file.hpp"
#include "duckdb/execution/operator/persistent/physical_copy_to_file.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/function/pragma_function.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/main/http/http_transport_manager.hpp"
#include "duckdb/main/http/http_retry_budget.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#include "duckdb/function/replacement_scan.hpp"
#include "duckdb/common/types/type_manager.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parallel/task_scheduler_pool.hpp"
#include "duckdb/catalog/catalog_entry/type_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/common/types/geometry_crs.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/compressed_file_system.hpp"
#include "duckdb/common/file_opener.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/multi_file/multi_file_reader.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/logical_type_info.hpp"
#include "duckdb/common/vector/array_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb/catalog/catalog_entry/window_function_catalog_entry.hpp"
#include "duckdb/parser/parsed_data/create_window_function_info.hpp"
#include "duckdb/main/extension_manager.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/grammar_change.hpp"
#include "duckdb/main/external_resource_type_registry.hpp"
#include "duckdb/main/external_resources_manager.hpp"
#include "duckdb/function/encoding_function.hpp"
#include "duckdb/execution/operator/csv_scanner/encode/csv_encoder.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/storage/buffer/block_handle.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include <cstdio>
#include <cstring>

using namespace duckdb;
namespace abi_layout = ibcpp::layout;
static_assert(IB_DUCKDB_PATCH == 0 || IB_DUCKDB_PATCH == 1);
constexpr bool patch = IB_DUCKDB_PATCH == 1;

#define SIZE(T, n) static_assert(sizeof(T) == (n), #T)
#define FIELD(T, f, n) static_assert(offsetof(T, f) == (n), #T "::" #f)

static_assert(uint8_t(LogicalTypeId::GEOMETRY) == 60 && uint8_t(LogicalTypeId::ANY) == 3);
static_assert(uint8_t(LogicalTypeInfoType::GEO_TYPE_INFO) == 13);
static_assert(uint8_t(PhysicalType::ARRAY) == 29 && uint8_t(VectorBufferType::ARRAY_BUFFER) == 4);
FIELD(VectorArrayBuffer, child, 88);
FIELD(VectorArrayBuffer, array_size, 96);
FIELD(VectorArrayBuffer, capacity, 104);
FIELD(ArrayTypeInfo, child_type, 56);
FIELD(ArrayTypeInfo, size, 64);
FIELD(EnumTypeInfo, values_insert_order, 56);
FIELD(EnumTypeInfo, dict_type, 80);
FIELD(EnumTypeInfo, dict_size, 88);
SIZE(GeoTypeInfo, 128);
FIELD(GeoTypeInfo, crs, 56);
SIZE(CoordinateReferenceSystem, 72);
FIELD(CoordinateReferenceSystem, definition, 8);
FIELD(CoordinateReferenceSystem, identifier, 40);
FIELD(CreateInfo, extension_name, abi_layout::extension_name);
FIELD(CreateTypeInfo, type, 320);
FIELD(CreateTypeInfo, query, 328);
FIELD(CreateTypeInfo, constructors, 336);
FIELD(TypeCatalogEntry, user_type, 328);
FIELD(TypeCatalogEntry, constructors, 336);
FIELD(TypeConstructor, bind_function, 176);
FIELD(BindLogicalTypeInput, base_type, 8);
SIZE(TypeConstructorSet, 56);
static_assert(uint8_t(CatalogType::TYPE_ENTRY) == 8);
SIZE(ColumnDefinition, 208);
SIZE(ColumnList, 112);
SIZE(CatalogEntryLookup, 144);
SIZE(ResolveScalarFunctionTypesInput, 48);
SIZE(StatementProperties, 136);
SIZE(StatementProperties::ModificationInfo, 32);
FIELD(StatementProperties, modified_databases, 56);
FIELD(StatementProperties, return_type, 114);
FIELD(GlobalBinderState, prop, 8);
FIELD(Binder, global_binder_state, 296);
SIZE(FunctionModifiedDatabasesInput, 16);
FIELD(ScalarFunctionCallbacks, get_modified_databases, 88);
SIZE(FunctionBindExpressionInput, 32);
FIELD(FunctionBindExpressionInput, bind_data, 16);
FIELD(FunctionBindExpressionInput, children, 24);
FIELD(TableFunction, bind_replace, 184);
FIELD(TableFunction, bind_operator, 192);
FIELD(BaseTableFunction, projection_pushdown, 273);
SIZE(IndexType, 120);
FIELD(IndexType, index_info, 88);
FIELD(IndexTypeSet, functions, 48);
FIELD(DBConfig, index_types, patch ? 1632 : 1576);
FIELD(LogicalOperator, type, 8);
FIELD(LogicalOperator, children, 16);
FIELD(LogicalOperator, expressions, 40);
FIELD(LogicalProjection, table_index, 104);
SIZE(LogicalAggregate, 232);
FIELD(LogicalAggregate, groups, 128);
SIZE(LogicalComparisonJoin, 248);
FIELD(LogicalJoin, join_type, 97);
FIELD(LogicalComparisonJoin, conditions, 160);
SIZE(JoinCondition, 40);
FIELD(JoinCondition, comparison, 16);
SIZE(LogicalOrder, 152);
SIZE(BoundOrderByNode, 24);
SIZE(LogicalLimit, 184);
FIELD(LogicalLimit, offset_val, 136);
SIZE(BoundAggregateExpression, 544);
FIELD(BoundAggregateExpression, children, 488);
FIELD(BoundAggregateExpression, aggr_type, 520);
SIZE(BoundOperatorExpression, 96);
FIELD(BoundOperatorExpression, children, 72);
static_assert(uint8_t(ExpressionClass::BOUND_OPERATOR) == 34 &&
              uint8_t(ExpressionType::OPERATOR_IS_NULL) == 14 && uint8_t(ExpressionType::OPERATOR_IS_NOT_NULL) == 15);
static_assert(uint8_t(ExpressionType::COMPARE_EQUAL) == 25 && uint8_t(ExpressionType::COMPARE_NOTEQUAL) == 26 &&
              uint8_t(ExpressionType::COMPARE_LESSTHAN) == 27 && uint8_t(ExpressionType::COMPARE_GREATERTHAN) == 28 &&
              uint8_t(ExpressionType::COMPARE_LESSTHANOREQUALTO) == 29 &&
              uint8_t(ExpressionType::COMPARE_GREATERTHANOREQUALTO) == 30);
SIZE(LogicalFilter, 128);
FIELD(LogicalFilter, projection_map, 104);
SIZE(LogicalGet, 1216);
FIELD(LogicalGet, table_index, 104);
FIELD(LogicalGet, function, 112);
FIELD(LogicalGet, bind_data, 600);
FIELD(LogicalGet, returned_types, 624);
FIELD(LogicalGet, names, 648);
FIELD(LogicalGet, projection_ids, 728);
FIELD(LogicalGet, table_filters, 752);
FIELD(LogicalGet, extra_info, 1008);
FIELD(LogicalGet, column_ids, 1192);
FIELD(BoundConjunctionExpression, children, 72);
FIELD(BoundFunctionExpression, children, 472);
static_assert(uint8_t(LogicalOperatorType::LOGICAL_GET) == 25 && uint8_t(LogicalOperatorType::LOGICAL_FILTER) == 2);
static_assert(uint8_t(ExpressionClass::BOUND_CONJUNCTION) == 30 && uint8_t(ExpressionClass::BOUND_FUNCTION) == 33);
static_assert(uint8_t(LogicalOperatorType::LOGICAL_PROJECTION) == 1 && uint8_t(LogicalOperatorType::LOGICAL_DUMMY_SCAN) == 29);
SIZE(BoundCastInfo, patch ? 40 : 32);
SIZE(BindCastInput, patch ? 40 : 32);
SIZE(CastParameters, 64);
SIZE(CastFunctionSet, 96);
SIZE(TypeManager, 16);
FIELD(TaskScheduler, pools, 56);
FIELD(TaskSchedulerPool, requested_thread_count, 64);
FIELD(TaskSchedulerPool, current_thread_count, 72);
SIZE(HTTPParams, patch ? 320 : 312);
FIELD(HTTPParams, http_util, patch ? 256 : 248);
FIELD(HTTPParams, keep_alive, patch ? 56 : 44);
SIZE(HTTPResponse, 256);
SIZE(HTTPHeaders, 112);
SIZE(BaseRequest, 304);
FIELD(BaseRequest, params, 216);
FIELD(GetRequestInfo, content_handler, 304);
SIZE(PutRequestInfo, patch ? 352 : 328);
SIZE(PostRequestInfo, 360);
SIZE(HTTPTransportConfig, 112);
SIZE(HTTPClientPool::ClientBucket, 240);
SIZE(HTTPTransportManager, 280);
SIZE(HTTPClient, 40);
SIZE(HTTPUtil, 112);
SIZE(HTTPRetryQuota, 64);
FIELD(HTTPRetryQuota, capacity, 48);
FIELD(HTTPRetryQuota, last_used_ms, 56);
FIELD(HTTPUtil, retry_quotas, 56);
FIELD(DBConfigOptions, http_proxy, 624);
static_assert(HTTPProxyPasswordSetting::SettingIndex == (patch ? 91 : 89));
static_assert(HTTPProxyUsernameSetting::SettingIndex == (patch ? 92 : 90));
#if IB_DUCKDB_PATCH
static_assert(HTTPRetryQuotaThrottledSetting::SettingIndex == 93);
static_assert(HTTPRetryThrottledWaitMsSetting::SettingIndex == 94);
#endif
SIZE(Identifier, 32);
FIELD(Identifier, value, 0);
SIZE(vector<Identifier>, 24);
SIZE(shared_ptr<const ScalarFunction>, 16);
FIELD(shared_ptr<const ScalarFunction>, internal, 0);
FIELD(CreateInfo, type, abi_layout::catalog_type);
static_assert(uint8_t(CatalogType::PRAGMA_FUNCTION_ENTRY) == 28 && uint8_t(CatalogType::COPY_FUNCTION_ENTRY) == 29);
static_assert(uint8_t(CatalogType::MACRO_ENTRY) == 30 && uint8_t(CatalogType::TABLE_MACRO_ENTRY) == 31);
FIELD(CreatePragmaFunctionInfo, functions, abi_layout::function_set);
FIELD(PragmaFunction, type, 176);
FIELD(PragmaFunction, query, 184);
FIELD(PragmaFunction, function, 192);
FIELD(PragmaFunction, function_info, 200);
FIELD(FunctionParameters, named_parameters, 24);
FIELD(FunctionParameters, function, 104);
FIELD(CreateMacroInfo, macros, 376);
FIELD(MacroFunction, types, 120);
FIELD(ScalarMacroFunction, expression, 144);
FIELD(TableMacroFunction, query_node, 144);
FIELD(ColumnRefExpression, column_names, 56);
FIELD(CreateCopyFunctionInfo, function, 320);
FIELD(CopyFunction, plan, 128);
FIELD(CopyFunction, execution_mode, 208);
FIELD(CopyFunction, initialize_operator, 216);
FIELD(CopyFunction, prepare_batch, 232);
FIELD(CopyFunction, flush_batch, 240);
FIELD(CopyFunction, desired_batch_size, 256);
FIELD(PhysicalOperator, type, 40);
FIELD(PhysicalCopyToFile, names, 984);
FIELD(PhysicalCopyToFile, file_path, 1032);
FIELD(PhysicalCopyToFile, per_thread_output, 1121);
FIELD(PhysicalCopyToFile, partition_columns, patch ? 1256 : 1200);
FIELD(PhysicalBatchCopyToFile, file_path, 984);
FIELD(PhysicalBatchCopyToFile, batch_size, patch ? 1080 : 1024);
SIZE(ColumnDataCollection, 120);
FIELD(ColumnDataCollection, count, 40);
FIELD(ColumnDataCollection, segments, 48);
FIELD(ColumnDataAllocator, allocated_size, 120);
FIELD(ColumnDataAllocator, managed_result_set, 144);
SIZE(ColumnDataCollectionSegment, 152);
FIELD(ColumnDataCollectionSegment, chunk_data, 64);
FIELD(ColumnDataCollectionSegment, vector_data, 88);
FIELD(ColumnDataCollectionSegment, child_indices, 112);
SIZE(ChunkMetaData, patch ? 128 : 104);
FIELD(ChunkMetaData, count, patch ? 104 : 80);
SIZE(VectorMetaData, 56);
FIELD(VectorMetaData, child_index, 40);
FIELD(VectorMetaData, next_data, 48);
FIELD(CopyFunction, copy_from_bind, 280);
FIELD(CopyFunction, copy_from_function, 288);
FIELD(CopyFunction, extension, 784);
FIELD(CopyFunction, function_info, 816);
FIELD(CopyInfo, file_path, 96);
FIELD(CopyInfo, options, 184);
SIZE(CopyInfo, 304);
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
static_assert(uint8_t(FunctionParameterKind::VAR_POSITIONAL) == abi_layout::varargs);
static_assert(uint8_t(FunctionParameterKind::STANDARD) == abi_layout::standard);
static_assert(uint8_t(FunctionParameterKind::KEYWORD_ONLY) == abi_layout::keyword);
static_assert(uint8_t(FunctionParameterKind::VAR_KEYWORD) == abi_layout::kwargs);
SIZE(FunctionParameter, abi_layout::parameter_size);
FIELD(FunctionParameter, name, 0);
#if IB_DUCKDB_PATCH
FIELD(FunctionParameter, named, 57);
#endif
FIELD(Function, extra_info, 40);
FIELD(Function, qualified_name, 72);
FIELD(FunctionParameter, type, abi_layout::parameter_type);
FIELD(FunctionParameter, default_value, abi_layout::default_value);
FIELD(FunctionParameter, kind, abi_layout::parameter_kind);
FIELD(FunctionSignature, parameters, 0);
FIELD(FunctionSignature, typed_kwargs, abi_layout::typed_kwargs);
FIELD(TypedKwargs, options, 0);
SIZE(TypedKwarg, abi_layout::option_size);
FIELD(TypedKwarg, name, 0);
FIELD(TypedKwarg, aliases, 32);
FIELD(TypedKwarg, type, abi_layout::option_type);
FIELD(FunctionSignature, return_type, abi_layout::result);
FIELD(ScalarFunction, signature, abi_layout::signature);
FIELD(TableFunction, signature, abi_layout::signature);
FIELD(AggregateFunction, signature, abi_layout::signature);
FIELD(ScalarFunction, properties, abi_layout::properties);
FIELD(AggregateFunction, properties, abi_layout::properties);
FIELD(FunctionProperties, stability, 0);
FIELD(FunctionProperties, null_handling, abi_layout::null_handling);
FIELD(FunctionProperties, capture_argument_aliases, 4);
FIELD(FunctionProperties, requires_expression_names, 5);
FIELD(FunctionProperties, requires_ordered_execution, 6);

FIELD(ExtensionLoader, db, 0);
FIELD(CreateSchemaInfo, options, 320);
FIELD(ExtensionCallbackManager, extension_schemas, 64);
FIELD(DuckCatalog, dependency_manager, patch ? 128 : 80);
FIELD(DuckCatalog, write_lock, patch ? 136 : 88);
SIZE(DependencyManager, 232);
FIELD(DependencyManager, subjects, 8);
FIELD(DependencyManager, dependents, 120);
SIZE(DuckSchemaEntry, 1504);
FIELD(DuckSchemaEntry, table_functions, 608);
FIELD(DuckSchemaEntry, functions, 944);
FIELD(DuckSchemaEntry, coordinate_systems, 1392);
SIZE(CatalogSet, 112);
FIELD(CatalogSet, catalog_lock, 8);
FIELD(CatalogSet, map, 56);
FIELD(CatalogSet, defaults, 104);
FIELD(DefaultGenerator, created_all_entries, 16);
FIELD(BufferPool, maximum_memory, 80);
FIELD(BufferPool, memory_usage, 256);
FIELD(BufferPool::MemoryUsage, memory_usage_caches, 256);
SIZE(BufferPool, 17024);
SIZE(BlockHandle, 72);
SIZE(BlockMemory, 184);
SIZE(FileBuffer, 64);
FIELD(BlockHandle, memory, 64);
FIELD(BlockMemory, buffer_manager, 16);
FIELD(BlockMemory, buffer, 96);
FIELD(BlockMemory, memory_usage, 136);
FIELD(BlockMemory, destroy_buffer_upon, 128);
FIELD(BufferHandle, handle, 0);
FIELD(BufferHandle, node, 16);
FIELD(FileBuffer, buffer, 16);
FIELD(FileBuffer, size, 24);
SIZE(BufferHandle, 24);
SIZE(DatabaseInstance, patch ? 1944 : 1880);
FIELD(DatabaseInstance, parser_cache, patch ? 1912 : 1856);
FIELD(ParserCache, matcher, 48);
SIZE(ParserCache, 192);
FIELD(ParserCache, extension_matchers, 112);
FIELD(ParserCache, passthrough_dialect, 184);
FIELD(ClientConfig, current_dialect, 376);
FIELD(ClientConfig, active_grammar_extensions, 416);
FIELD(ClientConfig, cached_grammar, 440);
FIELD(ClientConfig, connected_grammar, 456);
FIELD(DatabaseInstance, external_resource_type_registry, patch ? 1720 : 1664);
FIELD(DatabaseInstance, external_resources_manager, patch ? 1728 : 1672);
FIELD(DBConfig, encoding_functions, patch ? 1600 : 1544);
FIELD(EncodingFunctionSet, functions, 48);
FIELD(EncodingFunction, encode_function, 48);
FIELD(EncodingFunction, lookup_bytes, 64);
FIELD(ExternalResourceTypeRegistry, types, 48);
FIELD(ExternalResourcesManager, instances, 48);
FIELD(ExternalResourceType, search_path, 256);
FIELD(ExternalResource, deleter_payload, 208);
FIELD(CSVEncoderBuffer, encoded_buffer, 24);
SIZE(CSVEncoderBuffer, 40);
FIELD(DatabaseInstance, extension_manager, patch ? 1760 : 1704);
SIZE(ExtensionManager, 144);
FIELD(ExtensionManager, loaded_extensions_info, 56);
FIELD(ExtensionInfo, is_loaded, 112);
SIZE(ExtensionInfo, patch ? 168 : 136);
static_assert(uint8_t(CatalogType::WINDOW_FUNCTION_ENTRY) == abi_layout::window);
static_assert(uint8_t(ExpressionType::WINDOW_FUNCTION) == 111);
FIELD(WindowFunction, signature, abi_layout::signature);
FIELD(WindowFunction, properties, abi_layout::properties);
FIELD(WindowFunction, callbacks, 192);
FIELD(WindowFunction, function_info, 296);
FIELD(WindowFunction, window_enum, 312);
FIELD(BoundWindowFunction, window_enum, 288);
FIELD(BoundWindowFunction, definition, 296);
SIZE(BoundWindowFunction, 344);
SIZE(BindWindowFunctionInput, 56);
FIELD(WindowFunctionCatalogEntry, functions, 384);
FIELD(CreateWindowFunctionInfo, functions, abi_layout::function_set);
FIELD(WindowFunctionSet, functions, abi_layout::overloads);
FIELD(Function, name, 8);
FIELD(Function, extra_info, 40);
FIELD(Function, qualified_name, 72);
static_assert(static_cast<uint8_t>(CatalogType::WINDOW_FUNCTION_ENTRY) == 32);
SIZE(ExtensionCallbackManager, 88);
FIELD(ExtensionCallbackManager, callback_registry, 48);
FIELD(DBConfig, callback_manager, patch ? 1640 : 1584);
SIZE(PEGExpression, 48);
FIELD(PEGExpression, text, 8);
FIELD(PEGExpression, children, 24);
SIZE(GrammarChange, 176);
FIELD(GrammarChange, transform_process, 72);
FIELD(GrammarChange, find_cursor, 104);
SIZE(ParserExtension, 40);
FIELD(ParserExtension, parser_info, 24);
FIELD(MetaTransaction, transaction_validity, 24);
FIELD(ValidChecker, is_invalidated, 48);
FIELD(ValidChecker, invalidated_msg, 56);
FIELD(RegisteredStateManager, registered_state, 48);
FIELD(RegisteredStateManager, state_snapshot, 104);
FIELD(RegisteredStateManager, has_states, 120);
static_assert(GeneratedSettingInfo::MaxSettingIndex == (patch ? 144 : 140));
SIZE(ErrorData, 128);
SIZE(PlannerExtension, patch ? 40 : 32);
#if IB_DUCKDB_PATCH
static_assert(AllowParserOverrideExtensionSetting::SettingIndex == 5);
FIELD(TransactionContext, auto_commit, 8);
FIELD(MetaTransaction, all_transactions, 232);
FIELD(MetaTransaction, modified_database, 256);
FIELD(MetaTransaction, is_read_only, 264);
#endif
FIELD(TransactionContext, current_transaction, 16);
FIELD(ClientContext, transaction, patch ? 584 : 560);
FIELD(DatabaseInstance, config, 16);
FIELD(DatabaseInstance, buffer_manager, patch ? 1696 : 1640);
FIELD(DatabaseInstance, db_manager, patch ? 1712 : 1656);
FIELD(DatabaseInstance, object_cache, patch ? 1744 : 1688);
FIELD(DatabaseInstance, connection_manager, patch ? 1752 : 1696);
FIELD(DatabaseInstance, db_file_system, patch ? 1864 : 1808);
FIELD(DatabaseInstance, local_db_file_system, patch ? 1872 : 1816);
FIELD(DatabaseInstance, log_manager, patch ? 1880 : 1824);
FIELD(DatabaseInstance, metrics_manager, patch ? 1888 : 1832);
SIZE(MetricsManager, 72);
FIELD(MetricsManager, registered_metrics, 48);
SIZE(MetricInfo, 128);
FIELD(AttachedDatabase, catalog, 392);
FIELD(ScalarFunctionCatalogEntry, functions, 384);
FIELD(CatalogEntry, tags, 160);
SIZE(CatalogEntry, 256);
SIZE(InCatalogEntry, 264);
SIZE(StandardEntry, 328);
SIZE(TableCatalogEntry, 352);
SIZE(ViewCatalogEntry, 536);
FIELD(TableCatalogEntry, constraints, 328);
FIELD(ViewCatalogEntry, view_columns, 448);
FIELD(DBConfig, file_system, 72);
FIELD(DBConfig, secret_manager, 80);
FIELD(DBConfig, options, 104);
FIELD(DBConfig, error_manager, patch ? 1168 : 1112);
FIELD(DBConfig, buffer_pool, patch ? 1192 : 1136);
FIELD(DBConfig, user_settings, patch ? 1272 : 1216);
FIELD(GlobalUserSettings, extension_parameters, 72);
FIELD(ExtensionOption, setting_index, 104);
FIELD(ExtensionOption, info, 128);
FIELD(SecretManager, secret_functions, 56);
FIELD(SecretManager, secret_types, 112);
FIELD(SecretManager, secret_storages, 168);
FIELD(SecretManager, config, 232);
FIELD(SecretManager, db, 344);
FIELD(SecretManagerConfig, allow_persistent_secrets, 104);
FIELD(CreateSecretFunctionSet, functions, 32);
FIELD(CreateSecretFunction, named_parameters, 72);
FIELD(SecretType, extension, 72);
FIELD(CreateSecretInput, options, 152);
FIELD(CreateSecretInput, on_conflict, 208);
FIELD(CreateSecretInput, persist_type, 209);
FIELD(BaseSecret, name, 96);
FIELD(BaseSecret, serializable, 128);
FIELD(SecretEntry, secret, 40);
SIZE(SecretEntry, 48);
SIZE(SecretMatch, 16);
FIELD(SecretStorage, tie_break_offset, 40);
FIELD(SecretStorage, persistent, 48);
FIELD(LogManager, global_logger, 200);
FIELD(LogManager, db_instance, 232);
FIELD(LogManager, registered_log_types, 304);
FIELD(ObjectCache, non_evictable_entries, 144);
FIELD(ConnectionManager, connections, 48);
FIELD(ConnectionManager, connection_count, 104);
FIELD(ConnectionManager, current_connection_id, 112);
static_assert(AutoinstallKnownExtensionsSetting::SettingIndex == 16);
static_assert(AutoloadKnownExtensionsSetting::SettingIndex == 17);
static_assert(FileSearchPathSetting::SettingIndex == (patch ? 85 : 83));
static_assert(HomeDirectorySetting::SettingIndex == (patch ? 90 : 88));
SIZE(CatalogTransaction, 40);
SIZE(ClientContext, patch ? 856 : 832);
FIELD(ClientContext, db, 16);
FIELD(ClientContext, registered_state, patch ? 80 : 56);
FIELD(ClientContext, logger, patch ? 88 : 64);
FIELD(ClientContext, config, patch ? 104 : 80);
FIELD(ClientContext, client_data, patch ? 576 : 552);
FIELD(ClientContext, connection_id, patch ? 816 : 792);
FIELD(ClientContext, connection_type, patch ? 824 : 800);
FIELD(ClientConfig, user_settings, 264);
SIZE(ClientData, 168);
FIELD(ClientData, profiler, 0);
FIELD(ClientConfig, enable_profiler, 0);
SIZE(QueryProfiler, patch ? 528 : 368);
FIELD(QueryProfiler, context, 0);
FIELD(QueryProfiler, running, 8);
FIELD(QueryProfiler, root, 72);
FIELD(QueryProfiler, metrics, 80);
SIZE(GatheredMetrics, 192);
FIELD(GatheredMetrics, metrics, 136);
SIZE(ProfilingNode, patch ? 240 : 224);
FIELD(ProfilingNode, children, patch ? 216 : 200);
FIELD(OperatorMetrics, extra_info, patch ? 120 : 104);
static_assert(uint8_t(PhysicalOperatorType::RESULT_COLLECTOR) == 78);
FIELD(BoundTableFunction, get_metrics, 96);
FIELD(BoundTableFunction, pushdown_complex_filter, 104);
FIELD(BoundTableFunction, filter_pushdown, 274);
static_assert(uint8_t(TableFilterType::EXPRESSION_FILTER) == 9);
SIZE(ExpressionFilter, 48);
FIELD(ExpressionFilter, filter_type, 8);
FIELD(ExpressionFilter, expr, 16);
FIELD(ExpressionFilter, column_indexes, 24);
SIZE(TableFilterSet, 72);
FIELD(TableFilterSet, filters, 0);
FIELD(TableFilterSet, multi_column_filters, 48);
SIZE(TableFunctionGetMetricsInput, 40);
FIELD(QueryProfiler, query_metrics, patch ? 96 : 88);
FIELD(QueryMetrics, bytes_read, 64);
FIELD(QueryProfiler, is_explain_analyze, patch ? 520 : 360);
FIELD(ClientData, default_database, 104);
FIELD(ClientData, catalog_search_path, 96);
FIELD(ClientData, file_opener, 136);
FIELD(ClientData, client_file_system, 144);
FIELD(ClientData, client_buffer_manager, 152);
SIZE(CatalogSearchEntry, patch ? 96 : 72);
SIZE(CatalogSearchPath, 56);
FIELD(CatalogSearchPath, paths, 8);
FIELD(ExpressionExecutor, context, 32);
SIZE(BoundColumnRefExpression, 96);
FIELD(BoundColumnRefExpression, binding, 72);
FIELD(BoundColumnRefExpression, depth, 88);
FIELD(ColumnBinding, column_index, 8);
static_assert(uint8_t(ExpressionType::BOUND_COLUMN_REF) == 228 && uint8_t(ExpressionClass::BOUND_COLUMN_REF) == 28);
SIZE(BoundConstantExpression, 120);
FIELD(BoundConstantExpression, value, 72);
static_assert(uint8_t(ExpressionClass::BOUND_CONSTANT) == 31);
static_assert(uint8_t(ExpressionType::VALUE_CONSTANT) == 75);
FIELD(BoundFunctionExpression, function, 72);
FIELD(BoundFunctionExpression, bind_info, 496);
FIELD(ExecuteFunctionState, local_state, 176);

SIZE(OpenFileInfo, 48);
FIELD(OpenFileInfo, extended_info, 32);
SIZE(FileOpenFlags, 48);
FIELD(FileOpenFlags, flags, 0);
FIELD(FileOpenFlags, lock, 8);
FIELD(FileOpenFlags, caching_mode, 9);
FIELD(FileOpenFlags, request_sizing, 10);
FIELD(FileOpenFlags, compression, 16);
SIZE(FileHandle, 120);
FIELD(FileHandle, file_system, 8);
FIELD(FileHandle, path, 16);
FIELD(FileHandle, flags, 48);
FIELD(FileHandle, logger, 96);
FIELD(FileHandle, track_io, 112);
SIZE(FileMetadata, 160);
FIELD(FileMetadata, file_size, 0);
FIELD(FileMetadata, last_modification_time, 8);
FIELD(FileMetadata, file_type, 16);
FIELD(FileMetadata, device_id, 24);
FIELD(FileMetadata, file_id, 40);
FIELD(FileMetadata, version_tag, 56);
FIELD(FileMetadata, cache_valid_until, 88);
FIELD(FileMetadata, extended_file_info, 104);
SIZE(optional<FileMetadata>, 168);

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
FIELD(TableFunction, get_multi_file_reader, 352);
FIELD(BoundTableFunction, get_multi_file_reader, 176);
FIELD(TableFunctionBindInput, table_function, 48);
SIZE(FileGlobInput, 40);
FIELD(TableFunction, init_global, 200);
FIELD(TableFunction, init_local, 208);
FIELD(TableFunction, function, 216);
FIELD(TableFunction, pushdown_complex_filter, 280);
FIELD(TableFunction, get_table_entry, 336);
FIELD(TableFunction, projection_pushdown, 449);
FIELD(TableFunction, filter_pushdown, 450);
FIELD(TableFunction, return_type, 456);
FIELD(TableFunction, global_initialization, 484);
FIELD(TableFunction, parallelism, 488);
static_assert(uint8_t(TableFunctionParallelism::FORCE_SINGLE_THREADED) == 2);
FIELD(TableFunction, function_info, 464);
SIZE(BoundTableFunction, 488);
FIELD(BoundTableFunction, qualified_name, 320);
FIELD(BoundTableFunction, arguments, 408);
FIELD(BoundTableFunction, definition, 472);
SIZE(TableFunctionBindInput, 80);
SIZE(TableFunctionInitInput, 112);
FIELD(TableFunctionInitInput, column_indexes, 32);
FIELD(TableFunctionInitInput, projection_ids, 56);
FIELD(TableFunctionInitInput, filters, 80);
FIELD(TableFunctionInitInput, sample_options, 88);
FIELD(TableFunctionInitInput, multi_file_input, 104);
SIZE(TableFunctionInput, 80);
FIELD(TableFunctionInput, async_result, 24);
FIELD(TableFunctionInput, results_execution_mode, 64);
SIZE(ReplacementScan, 16);
FIELD(ReplacementScan, data, 8);
SIZE(ReplacementScanInput, 80);
FIELD(ReplacementScanInput, catalog_name, 56);
FIELD(ClientConfig, replacement_scans, 176);
static_assert(uint8_t(TableReferenceType::SUBQUERY) == 2 && uint8_t(TableReferenceType::TABLE_FUNCTION) == 5);
static_assert(uint8_t(StatementType::SELECT_STATEMENT) == 1 && uint8_t(QueryNodeType::SELECT_NODE) == 1);
static_assert(uint8_t(ExpressionType::FUNCTION) == 140 && uint8_t(ExpressionClass::FUNCTION) == 9);
FIELD(SubqueryRef, subquery, 104);
FIELD(SelectStatement, node, 120);
FIELD(SelectNode, from_table, 144);
FIELD(BaseExpression, alias, 16);
FIELD(FunctionArgument, name, 0);
SIZE(TableFunctionRef, 144);
FIELD(TableRef, alias, 16);
FIELD(TableRef, sample, 48);
FIELD(TableRef, external_dependency, 64);
FIELD(TableFunctionRef, function, 104);
FIELD(TableFunctionRef, bind_info, 112);
FIELD(TableFunctionRef, subquery, 128);
FIELD(TableFunctionRef, with_ordinality, 136);
SIZE(FunctionExpression, 176);
FIELD(FunctionExpression, qualified_name, 56);
FIELD(FunctionExpression, is_operator, 112);
FIELD(FunctionExpression, arguments, 120);
FIELD(FunctionExpression, distinct, 144);
FIELD(FunctionExpression, filter, 152);
FIELD(FunctionExpression, order_bys, 160);
FIELD(FunctionExpression, export_state, 168);
FIELD(OrderModifier, orders, 16);
SIZE(FunctionArgument, 40);
FIELD(FunctionArgument, expression, 32);
SIZE(ConstantExpression, 96);
FIELD(ConstantExpression, literal, 56);
FIELD(Literal, text, 8);
static_assert(uint8_t(ExpressionClass::CONSTANT) == 7 && uint8_t(LiteralKind::POINTER) == 8);
static_assert(uint8_t(LogicalTypeId::POINTER) == 51);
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
bool filesystem_slots() {
    using Open = unique_ptr<FileHandle> (FileSystem::*)(const string &, FileOpenFlags, optional_ptr<FileOpener>);
    using Transfer = int64_t (FileSystem::*)(FileHandle &, void *, int64_t);
    using Positioned = void (FileSystem::*)(FileHandle &, void *, int64_t, idx_t);
    using List = bool (FileSystem::*)(const string &, const std::function<void(const string &, bool)> &, FileOpener *);
    using Glob = vector<OpenFileInfo> (FileSystem::*)(const string &, FileOpener *);
    using Client = optional_ptr<ClientContext> (FileOpener::*)();
    using Database = optional_ptr<DatabaseInstance> (FileOpener::*)();
    using ListCsv = shared_ptr<MultiFileList> (MultiFileReader::*)(ClientContext &, const vector<string> &, const FileGlobInput &);
    return SLOT(MultiFileList::GetAllFiles, 4) &&
           slot(ListCsv(&MultiFileReader::CreateFileList), 3, "CreateFileList") &&
           slot(Client(&FileOpener::TryGetClientContext), 4, "TryGetClientContext") &&
           slot(Database(&FileOpener::TryGetDatabase), 5, "TryGetDatabase") &&
           SLOT(FileOpener::GetLogger, 7) &&
           SLOT(FileHandle::GetProgress, 2) &&
           SLOT(FileHandle::GetFileCompressionType, 3) &&
           SLOT(FileHandle::CanSeek, 4) &&
           SLOT(FileHandle::Close, 5) &&
           slot(Open(&FileSystem::OpenFile), 2, "OpenFile") &&
           slot(Positioned(&FileSystem::Read), 4, "positional Read") &&
           slot(Positioned(&FileSystem::Write), 5, "positional Write") &&
           slot(Transfer(&FileSystem::Read), 6, "Read") &&
           slot(Transfer(&FileSystem::Write), 7, "Write") &&
           SLOT(FileSystem::GetFileSize, 9) &&
           SLOT(FileSystem::Stats, 14) &&
           SLOT(FileSystem::GetStatsIfExists, 15) &&
           SLOT(FileSystem::Truncate, 16) &&
           SLOT(FileSystem::DirectoryExists, 17) &&
           SLOT(FileSystem::CreateDirectory, 18) &&
           SLOT(FileSystem::CreateDirectoryExtended, 19) &&
           SLOT(FileSystem::CreateDirectoriesRecursive, 20) &&
           slot(List(&FileSystem::ListFiles), 23, "ListFiles") &&
           SLOT(FileSystem::FileExists, 25) &&
           SLOT(FileSystem::FileSync, 30) &&
           SLOT(FileSystem::AbortFileWrite, 31) &&
           slot(Glob(&FileSystem::Glob), 36, "Glob") &&
           SLOT(FileSystem::RegisterSubSystem, 37) &&
           SLOT(FileSystem::RegisterCompressionFilesystem, 38) &&
           SLOT(FileSystem::UnregisterSubSystem, 39) &&
           SLOT(FileSystem::ExtractSubSystem, 40) &&
           SLOT(FileSystem::CanHandleFile, 42) &&
           SLOT(FileSystem::Seek, 43) &&
           SLOT(FileSystem::Reset, 44) &&
           SLOT(FileSystem::SeekPosition, 45) &&
           SLOT(FileSystem::OpenCompressedFile, 51) &&
           SLOT(FileSystem::IsLocalFileSystem, 52) &&
           SLOT(FileSystem::GetName, 53) &&
           SLOT(FileSystem::SetDisabledFileSystems, 54) &&
           SLOT(FileSystem::SubSystemIsDisabled, 55) &&
           SLOT(FileSystem::IsDisabledForPath, 56) &&
           SLOT(FileSystem::CanonicalizePath, 57) &&
           SLOT(FileSystem::OpenFileExtended, 58) &&
           SLOT(FileSystem::SupportsGlobExtended, 63) &&
           SLOT(CompressedFileSystem::GetCompressionType, 64);
}

int main() {
    using Scan = TableFunction (TableCatalogEntry::*)(ClientContext &, unique_ptr<FunctionData> &);
    using LookupScan = TableFunction (TableCatalogEntry::*)(ClientContext &, unique_ptr<FunctionData> &,
                                                            const EntryLookupInfo &);
    using Equal = bool (FunctionData::*)(const FunctionData &) const;
    using CreateSchema = optional_ptr<CatalogEntry> (Catalog::*)(CatalogTransaction, CreateSchemaInfo &);
    return !(filesystem_slots() &&
             SLOT(BufferManager::Unpin, 12) &&
             SLOT(BufferManager::GetUsedMemory, 13) &&
             SLOT(BufferManager::GetBufferAllocator, 23) &&
             SLOT(BufferManager::GetBufferPool, 36) &&
             SLOT(BufferManager::DeleteTemporaryFile, 44) &&
             SLOT(SecretManager::SetEnablePersistentSecrets, 2) &&
             SLOT(SecretManager::PersistentSecretsEnabled, 4) &&
             SLOT(BaseSecret::MatchScore, 2) &&
             SLOT(BaseSecret::Clone, 5) &&
             SLOT(SecretStorage::StoreSecret, 3) &&
             SLOT(SecretStorage::LookupSecret, 6) &&
             SLOT(SecretStorage::GetSecretByName, 7) &&
             SLOT(Logger::ShouldLog, 2) &&
             SLOT(LogicalOperator::ParamsToString, 6) &&
             SLOT(TreeRenderer::Finish, 3) &&
             SLOT(TreeRenderer::RenderProfiler, 9) &&
             SLOT(BaseTreeRenderer::Render, 2) &&
             SLOT(CreateInfo::Copy, 3) &&
             slot(CreateSchema(&Catalog::CreateSchema), 8, "CreateSchema") &&
             SLOT(Catalog::GetDependencyManager, patch ? 45 : 44) &&
             SLOT(Catalog::GetCatalogVersion, 6) &&
             SLOT(Catalog::LookupSchema, 9) &&
             SLOT(FileOpener::GetHTTPUtil, 6) &&
             SLOT(TableRef::ToString, 2) &&
             SLOT(BaseExpression::ToString, 8) &&
             SLOT(BufferManager::GetMaxMemory, 14) &&
             SLOT(BufferManager::GetUsedSwap, 15) &&
             SLOT(BufferManager::ReserveMemory, 24) &&
             SLOT(BufferManager::FreeReservedMemory, 25) &&
             SLOT(Expression::Copy, patch ? 19 : 18) &&
             SLOT(Catalog::TryLookupEntryInternal, patch ? 49 : 48) &&
             SLOT(TableCatalogEntry::GetColumns, 21) &&
             SLOT(TableCatalogEntry::GetStorage, 22) &&
             slot(Scan(&TableCatalogEntry::GetScanFunction), 26, "GetScanFunction") &&
             slot(LookupScan(&TableCatalogEntry::GetScanFunction), 27, "GetScanFunction(lookup)") &&
             SLOT(FunctionData::Copy, 2) &&
             slot(Equal(&FunctionData::Equals), 3, "FunctionData::Equals") &&
             SLOT(FunctionData::SupportStatementCache, 4) &&
             SLOT(GlobalTableFunctionState::MaxThreads, 2) &&
             SLOT(TableCatalogEntry::GetVirtualColumns, 37) &&
             SLOT(TableCatalogEntry::GetRowIdColumns, 38) &&
             SLOT(TableCatalogEntry::IsDuckTable, 28) &&
             SLOT(TableCatalogEntry::TryGetDuckTableEntry, 29) &&
             SLOT(ViewCatalogEntry::GetColumnInfo, 16) &&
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
