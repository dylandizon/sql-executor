#pragma once

#include <memory>
#include <optional>
#include <string>

#include "opt/ir/plan_node.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/exec/pipeline.hpp"

namespace vec::exec {

/// Lowers an `opt::PhysicalPlanNodePtr` tree via `std::visit` into a push-based Pipeline DAG.
class PlanLowerer {
public:
    explicit PlanLowerer(const catalog::Catalog& catalog) : catalog_(catalog) {}

    struct LoweredPlan {
        std::shared_ptr<Pipeline> root_pipeline;
        std::shared_ptr<ResultCollectorSink> collector;
    };

    LoweredPlan Lower(const opt::PhysicalPlanNodePtr& physical_plan,
                      std::optional<size_t> limit = std::nullopt) const;

private:
    const catalog::Catalog& catalog_;
};

/// Executes an optimized `libopt` physical plan end-to-end and returns materialized results.
QueryResult ExecutePlan(const catalog::Catalog& catalog,
                        const opt::PhysicalPlanNodePtr& physical_plan,
                        std::optional<size_t> limit = std::nullopt);

/// Formats a logical plan tree and an optimized physical plan tree (with estimated rows & cost).
std::string ExplainPlan(const catalog::Catalog& catalog,
                        const opt::LogicalPlanNodePtr& logical_plan,
                        const opt::PhysicalPlanNodePtr& physical_plan);

}  // namespace vec::exec
