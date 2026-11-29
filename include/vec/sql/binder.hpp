#pragma once

#include <functional>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "opt/common/types.hpp"
#include "opt/ir/plan_node.hpp"
#include "opt/ir/scalar_expr.hpp"
#include "opt/properties/physical_props.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/exec/plan_lowering.hpp"
#include "vec/sql/ast.hpp"
#include "vec/vector/types.hpp"

namespace vec::sql {

struct ComputedCol {
    opt::ColumnId col_id;
    opt::ScalarExprPtr expr;
    std::function<void(const std::vector<opt::ColumnId>&, const std::vector<vector::DataType>&,
                       const vector::DataChunk&, vector::ColumnVector&)>
        custom_eval;
    std::vector<opt::ColumnId> referenced_cols;
    vector::DataType custom_type{vector::DataType::kFloat64};
};

struct BoundQuery {
    opt::LogicalPlanNodePtr logical_plan;
    opt::PropertySet required_props;

    // Optional computed expressions evaluated before Aggregate (e.g., SUM(a * b))
    std::vector<ComputedCol> pre_agg_exprs;
    // Optional post-join/post-scan custom filters (e.g., LIKE, IN-subquery)
    std::vector<exec::PostJoinFilter> post_join_filters;
    // Optional engine-side aggregate+sort fallback when GROUP BY uses computed expressions
    std::optional<exec::FallbackAggregate> fallback_agg;
    // Optional post-aggregate HAVING predicate
    opt::ScalarExprPtr having_pred;
    // Final SELECT expressions (if computed/reordered) and column names
    std::vector<opt::ScalarExprPtr> post_project_exprs;
    std::vector<opt::ColumnId> post_project_col_ids;
    std::vector<std::string> output_names;
    std::optional<size_t> limit;
};

class Binder {
public:
    explicit Binder(const catalog::Catalog& catalog) : catalog_(catalog) {}

    BoundQuery Bind(const SelectStatement& stmt);

private:
    struct ColBinding {
        opt::ColumnId opt_id;
        storage::LogicalType logical_type;
        vector::DataType physical_type;
        std::string table_alias;
        std::string col_name;
        std::string qualified_name;
    };

    const ColBinding& ResolveColumn(const ColumnRefAst& ref) const;
    opt::ScalarExprPtr BindExpr(const ExprPtr& expr);
    bool TryEvalConstDate(const ExprPtr& expr, int64_t& out_days) const;
    bool TryEvalConstNumeric(const ExprPtr& expr, double& out_val, bool& is_int) const;

    const catalog::Catalog& catalog_;
    std::vector<ColBinding> scope_;
    uint32_t next_synth_id_{100000};
};

}  // namespace vec::sql
