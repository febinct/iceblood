#pragma once
#include <memory>
#include <vector>

namespace ibcpp {
// Host readers callable from a package's private system catalog.
std::vector<std::shared_ptr<const void>> csv_functions();
}
