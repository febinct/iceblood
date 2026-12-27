#pragma once
#include "catalog.hpp"
#include "config_services.hpp"

namespace ibcpp {
void add_dialect(Module &, std::shared_ptr<void>);
void add_grammar(Module &, const std::string &, std::shared_ptr<void>);
void *package_symbol(Module &, const char *);
bool has_statement_parser(Module &);
std::unique_ptr<void, Destroy> parse_statement(Module &, void *client, const std::string &sql);
void publish_syntax(Module &, const std::vector<ParserHook> &,
                    const std::vector<std::shared_ptr<void>> &, const Names<std::shared_ptr<void>> &);
}
