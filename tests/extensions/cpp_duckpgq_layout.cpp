// Optional ABI check for the exact community build. Compile with
// -fno-access-control -Wno-invalid-offsetof, including
// DuckPGQ 7e300af593/src/include and DuckDB 2.0.1/src/include.
#include <duckpgq_state.hpp>
#include <cstddef>
#include <type_traits>

using namespace duckdb;
static_assert(std::is_base_of_v<ClientContextState, DuckPGQState>);
static_assert(sizeof(ClientContextState) == 8 && sizeof(DuckPGQState) == 296);
static_assert(offsetof(DuckPGQState, parse_data) == 8);
static_assert(offsetof(DuckPGQState, registered_property_graphs) == 16);
static_assert(offsetof(DuckPGQState, csr_list) == 72);
static_assert(offsetof(DuckPGQState, csr_lock) == 128);
static_assert(offsetof(DuckPGQState, csr_to_delete) == 176);
static_assert(offsetof(DuckPGQState, next_csr_id) == 232);
static_assert(offsetof(DuckPGQState, initialization_lock) == 240);
static_assert(offsetof(DuckPGQState, initialized) == 288);
static_assert(sizeof(CSR) == 120 && offsetof(CSR, v) == 0);
static_assert(offsetof(CSR, e) == 8 && offsetof(CSR, edge_ids) == 32);
static_assert(offsetof(CSR, w) == 56 && offsetof(CSR, w_double) == 80);
static_assert(offsetof(CSR, initialized_v) == 104 && offsetof(CSR, initialized_e) == 105);
static_assert(offsetof(CSR, initialized_w) == 106 && offsetof(CSR, vsize) == 112);
static_assert(sizeof(decltype(DuckPGQState::csr_list)::mapped_type) == sizeof(void *));
