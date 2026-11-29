#pragma once

#include <string>

#include "opt/catalog/catalog.hpp"
#include "opt/ir/plan_node.hpp"

namespace vec::catalog {

/// Formats an optimized `libopt` physical plan tree into a human-readable string
/// with operator names, estimated rows, and costs.
std::string FormatPhysicalPlan(const opt::PhysicalPlanNodePtr& plan,
                               const opt::Catalog* catalog = nullptr);

}  // namespace vec::catalog
