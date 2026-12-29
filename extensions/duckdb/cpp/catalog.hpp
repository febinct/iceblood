#pragma once
#include "loaded.hpp"

namespace ibcpp {
// The package calls its own hash and equality functions on these maps.
template<class T> using Names = std::unordered_map<std::string, T, IdentifierHash, IdentifierEqual>;

Module &connection_module(void *db);
struct LogicalType;
const LogicalType *registered_type(Module &, const std::string &name);
const std::shared_ptr<const void> &division_definition(bool integral);
// Called once when a client starts. Metadata is fetched lazily on lookup.
std::string refresh_catalog(Module &);
std::string relation_identity(const std::string &database, const std::string &schema, const std::string &table);
std::vector<std::shared_ptr<void>> attached_catalogs(Module &);
std::shared_ptr<void> make_temporary_catalog(Module &);
// One shared system catalog per worker. Load dependencies first and publish
// the completed function sets after the last entry point returns.
void load_catalog(Module &, void (*entry)(void *));
}
