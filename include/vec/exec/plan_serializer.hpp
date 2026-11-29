#pragma once

#include <optional>
#include <string>
#include <vector>

#include "opt/ir/plan_node.hpp"

namespace vec::exec {

struct DeserializedPlan {
    opt::PhysicalPlanNodePtr plan;
    std::vector<std::string> output_names;
    std::optional<size_t> limit;
};

/// Serializes an `opt::PhysicalPlanNodePtr` tree (all 10 PhysicalOp variants and ScalarExprs)
/// to a JSON string for deterministic plan replay.
std::string SerializePhysicalPlanJson(const opt::PhysicalPlanNodePtr& plan,
                                      const std::vector<std::string>& output_names = {},
                                      std::optional<size_t> limit = std::nullopt);

/// Deserializes a JSON string produced by `SerializePhysicalPlanJson` back into a
/// `PhysicalPlanNodePtr` tree, output column names, and optional LIMIT.
DeserializedPlan DeserializePhysicalPlanJson(const std::string& json_str);

}  // namespace vec::exec
