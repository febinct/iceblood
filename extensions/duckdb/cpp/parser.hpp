#pragma once
#include "abi.hpp"
#include <optional>

namespace duckdb { struct SQLStatement; }

namespace ibcpp {
// The package compiles its own grammar. Clients share the database cache
// but may select different grammars in their local configurations.
std::shared_ptr<void> make_parser_cache();
void name_table_arguments(void *reference);
std::optional<std::string> parsed_expression_name(const std::string &sql);
std::unique_ptr<duckdb::SQLStatement> select_statement(const std::string &sql);
std::unique_ptr<void, Destroy> simple_select(const std::string &sql);
}
