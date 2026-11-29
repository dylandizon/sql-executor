#pragma once

#include <memory>
#include <optional>
#include <string>

#include "opt/ir/plan_node.hpp"
#include "opt/ir/scalar_expr.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/exec/operators.hpp"
#include "vec/exec/pipeline.hpp"
#include "vec/exec/telemetry.hpp"

namespace vec::exec {

struct PreAggProjection {
    opt::ColumnId col_id;
    opt::ScalarExprPtr expr;
    std::function<void(const std::vector<opt::ColumnId>&, const std::vector<vector::DataType>&,
                       const vector::DataChunk&, vector::ColumnVector&)>
        custom_eval;
    std::vector<opt::ColumnId> referenced_cols;
    vector::DataType custom_type{vector::DataType::kFloat64};
};

struct PostJoinFilter {
    CustomFilterOperator::FilterFn fn;
    std::vector<opt::ColumnId> referenced_cols;
};

struct FallbackAggregate {
    std::vector<opt::ColumnId> group_by_cols;
    std::vector<opt::AggExpr> agg_exprs;
    std::vector<opt::SortKey> sort_keys;
};

struct LoweringHooks {
    std::vector<PreAggProjection> pre_agg_exprs;
    std::vector<PostJoinFilter> post_join_filters;
    std::optional<FallbackAggregate> fallback_agg;
    opt::ScalarExprPtr having_pred;
    std::vector<opt::ScalarExprPtr> post_project_exprs;
    std::vector<opt::ColumnId> post_project_col_ids;
};

/// Lowers an `opt::PhysicalPlanNodePtr` tree via `std::visit` into a push-based Pipeline DAG.
class PlanLowerer {
public:
    explicit PlanLowerer(const catalog::Catalog& catalog) : catalog_(catalog) {}

    struct LoweredPlan {
        std::shared_ptr<Pipeline> root_pipeline;
        std::shared_ptr<ResultCollectorSink> collector;
        std::shared_ptr<PlanProfile> profile;
    };

    LoweredPlan Lower(const opt::PhysicalPlanNodePtr& physical_plan,
                      std::optional<size_t> limit = std::nullopt,
                      const LoweringHooks& hooks = {}) const;

private:
    const catalog::Catalog& catalog_;
};

/// Executes an optimized `libopt` physical plan end-to-end and returns materialized results.
QueryResult ExecutePlan(const catalog::Catalog& catalog,
                        const opt::PhysicalPlanNodePtr& physical_plan,
                        std::optional<size_t> limit = std::nullopt,
                        const LoweringHooks& hooks = {},
                        size_t num_threads = 1,
                        PlanProfile* out_profile = nullptr);

/// Formats a logical plan tree and an optimized physical plan tree (with estimated rows & cost).
std::string ExplainPlan(const catalog::Catalog& catalog,
                        const opt::LogicalPlanNodePtr& logical_plan,
                        const opt::PhysicalPlanNodePtr& physical_plan);

}  // namespace vec::exec
