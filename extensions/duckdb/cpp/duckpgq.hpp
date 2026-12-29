#pragma once
#include "context.hpp"

namespace ibcpp {
// Only these entry points have a contract for a vertex-only CSR.
bool pgq_vertex_function(const Function &);
void attach_pgq_vertices(Context &, const Function &, const ib_call &);
}
