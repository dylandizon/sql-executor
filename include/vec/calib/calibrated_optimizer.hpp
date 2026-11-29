#pragma once

#include <optional>

#include "opt/catalog/catalog.hpp"
#include "opt/ir/plan_node.hpp"
#include "opt/optimizer/optimizer.hpp"
#include "opt/properties/physical_props.hpp"
#include "vec/calib/cost_fitter.hpp"

namespace vec::calib {

/// Computes local operator cost using `weights` (mirroring `opt::CostModel::EstimateLocalCost`).
opt::Cost EstimateLocalCostWithWeights(const opt::PhysicalOp& op, opt::Cardinality output_rows,
                                       const std::vector<opt::Cardinality>& child_rows,
                                       const opt::Catalog& catalog, const CostWeights& weights);

/// Optimizes `logical_plan` under `required_props`. When `weights` is provided,
/// explores without premature default-cost pruning and extracts the minimum-cost
/// physical plan from `opt::Memo` using `weights`.
opt::OptimizeResult OptimizeWithWeights(const opt::Catalog& catalog,
                                        const opt::LogicalPlanNodePtr& logical_plan,
                                        const opt::PropertySet& required_props,
                                        const std::optional<CostWeights>& weights);

}  // namespace vec::calib
