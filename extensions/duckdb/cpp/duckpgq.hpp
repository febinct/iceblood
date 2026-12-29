#pragma once
#include "context.hpp"

namespace ibcpp {
// Only the pinned package and exact CSR signatures can share this state.
bool pgq_csr_function(const Function &);
void attach_pgq_csr(Context &, const Function &, const ib_call &, bool execute);
}
