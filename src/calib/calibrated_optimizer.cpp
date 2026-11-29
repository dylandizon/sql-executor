#include "vec/calib/calibrated_optimizer.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <variant>
#include <vector>

#include "opt/cost/cardinality.hpp"
#include "opt/ir/operators.hpp"
#include "opt/memo/memo.hpp"

namespace vec::calib {

namespace {

opt::PhysicalOp ToPhysicalOp(const opt::Operator& op) {
    return std::visit(
        [](const auto& node) -> opt::PhysicalOp {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, opt::SeqScan> || std::is_same_v<T, opt::IndexScan> ||
                          std::is_same_v<T, opt::Filter> || std::is_same_v<T, opt::Project> ||
                          std::is_same_v<T, opt::HashJoin> ||
                          std::is_same_v<T, opt::SortMergeJoin> ||
                          std::is_same_v<T, opt::NestedLoopJoin> ||
                          std::is_same_v<T, opt::HashAggregate> ||
                          std::is_same_v<T, opt::StreamAggregate> ||
                          std::is_same_v<T, opt::Sort>) {
                return node;
            } else {
                throw std::runtime_error("Expected PhysicalOp in CalibratedOptimizer");
            }
        },
        op);
}

opt::PropertySet MakeAscPropertySet(const std::vector<opt::ColumnId>& cols) {
    opt::PropertySet ps;
    ps.sort_order.reserve(cols.size());
    for (opt::ColumnId cid : cols) {
        ps.sort_order.push_back(opt::SortSpec{cid, opt::SortDirection::kAsc});
    }
    return ps;
}

opt::PropertySet ToPropertySet(const std::vector<opt::SortKey>& keys) {
    opt::PropertySet ps;
    ps.sort_order.reserve(keys.size());
    for (const auto& k : keys) {
        ps.sort_order.push_back(opt::SortSpec{
            k.column_id, k.ascending ? opt::SortDirection::kAsc : opt::SortDirection::kDesc});
    }
    return ps;
}

opt::PropertySet DeliveredProps(const opt::PhysicalOp& op, const opt::Catalog& catalog) {
    return std::visit(
        [&](const auto& node) -> opt::PropertySet {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, opt::Sort>) {
                return ToPropertySet(node.sort_keys);
            } else if constexpr (std::is_same_v<T, opt::IndexScan>) {
                return ToPropertySet(catalog.GetIndex(node.index_id).key_columns);
            } else if constexpr (std::is_same_v<T, opt::StreamAggregate>) {
                return MakeAscPropertySet(node.group_by_cols);
            } else {
                return opt::PropertySet::Empty();
            }
        },
        op);
}

struct ExtractState {
    const opt::Memo& memo;
    const opt::Catalog& catalog;
    const CostWeights& weights;
    std::map<std::pair<opt::GroupId, opt::PropertySet>,
             std::pair<opt::Cost, opt::PhysicalPlanNodePtr>>
        cache;
    std::set<std::pair<opt::GroupId, opt::PropertySet>> active;

    std::pair<opt::Cost, opt::PhysicalPlanNodePtr> Extract(opt::GroupId raw_gid,
                                                           const opt::PropertySet& req) {
        const opt::GroupId gid = memo.ResolveGroupId(raw_gid);
        const auto key = std::make_pair(gid, req);

        if (auto it = cache.find(key); it != cache.end()) {
            return it->second;
        }
        if (active.contains(key)) {
            return {std::numeric_limits<opt::Cost>::infinity(), nullptr};
        }
        active.insert(key);

        const auto& group = memo.GetGroup(gid);
        const opt::Cardinality out_rows =
            group.logical_props ? group.logical_props->estimated_rows : 1.0;

        opt::Cost best_cost = std::numeric_limits<opt::Cost>::infinity();
        opt::PhysicalPlanNodePtr best_node;

        for (opt::ExprId eid : group.physical_exprs) {
            const auto& gexpr = memo.GetExpression(eid);
            if (gexpr.is_deleted) continue;

            const opt::PhysicalOp phys_op = ToPhysicalOp(gexpr.op);
            const bool is_passthrough =
                std::holds_alternative<opt::Filter>(phys_op) ||
                std::holds_alternative<opt::Project>(phys_op);

            if (!req.IsEmpty() && !is_passthrough) {
                const auto delivered = DeliveredProps(phys_op, catalog);
                if (!delivered.Satisfies(req)) continue;
            }

            // Determine required properties for each child
            std::vector<opt::PropertySet> child_reqs(gexpr.child_groups.size(),
                                                     opt::PropertySet::Empty());
            if (is_passthrough && !child_reqs.empty()) {
                child_reqs[0] = req;
            } else if (const auto* smj = std::get_if<opt::SortMergeJoin>(&phys_op)) {
                if (child_reqs.size() >= 2) {
                    child_reqs[0] = MakeAscPropertySet(smj->left_keys);
                    child_reqs[1] = MakeAscPropertySet(smj->right_keys);
                }
            } else if (const auto* sagg = std::get_if<opt::StreamAggregate>(&phys_op)) {
                if (!child_reqs.empty()) {
                    child_reqs[0] = MakeAscPropertySet(sagg->group_by_cols);
                }
            }

            std::vector<opt::PhysicalPlanNodePtr> child_plans;
            std::vector<opt::Cardinality> child_rows;
            child_plans.reserve(gexpr.child_groups.size());
            child_rows.reserve(gexpr.child_groups.size());

            opt::Cost total_child_cost = 0.0;
            bool children_ok = true;
            for (size_t i = 0; i < gexpr.child_groups.size(); ++i) {
                const opt::GroupId cgid = memo.ResolveGroupId(gexpr.child_groups[i]);
                const auto& cg = memo.GetGroup(cgid);
                child_rows.push_back(cg.logical_props ? cg.logical_props->estimated_rows : 1.0);

                auto [ccost, cplan] = Extract(cgid, child_reqs[i]);
                if (!cplan || !std::isfinite(ccost)) {
                    children_ok = false;
                    break;
                }
                total_child_cost += ccost;
                child_plans.push_back(std::move(cplan));
            }
            if (!children_ok) continue;

            const opt::Cost local_cost =
                EstimateLocalCostWithWeights(phys_op, out_rows, child_rows, catalog, weights);
            const opt::Cost total_cost = local_cost + total_child_cost;

            if (total_cost < best_cost) {
                best_cost = total_cost;
                best_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
                    phys_op,
                    gid,
                    eid,
                    total_cost,
                    out_rows,
                    std::move(child_plans),
                });
            }
        }

        active.erase(key);
        cache.emplace(key, std::make_pair(best_cost, best_node));
        return {best_cost, best_node};
    }
};

}  // namespace

opt::Cost EstimateLocalCostWithWeights(const opt::PhysicalOp& op, opt::Cardinality output_rows,
                                       const std::vector<opt::Cardinality>& child_rows,
                                       const opt::Catalog& catalog, const CostWeights& w) {
    return std::visit(
        [&](const auto& node) -> opt::Cost {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, opt::SeqScan>) {
                const double rows =
                    std::max(1.0, static_cast<double>(catalog.GetTable(node.table_id).row_count));
                return rows * (w.seq_io_cost_per_row + w.cpu_tuple_cost);
            } else if constexpr (std::is_same_v<T, opt::IndexScan>) {
                const double table_rows =
                    std::max(1.0, static_cast<double>(catalog.GetTable(node.table_id).row_count));
                const double sel =
                    opt::CardinalityEstimator::EstimateSelectivity(node.pushed_predicate, catalog);
                const double fetched = std::max(1.0, table_rows * sel);
                return w.index_lookup_overhead +
                       fetched * (w.random_io_cost_per_row + w.cpu_tuple_cost);
            } else if constexpr (std::is_same_v<T, opt::Filter>) {
                const double in_rows = child_rows.empty() ? output_rows : child_rows[0];
                return in_rows * w.cpu_filter_cost;
            } else if constexpr (std::is_same_v<T, opt::Project>) {
                const double in_rows = child_rows.empty() ? output_rows : child_rows[0];
                return in_rows * w.cpu_project_cost;
            } else if constexpr (std::is_same_v<T, opt::HashJoin>) {
                const double left_r = child_rows.size() > 0 ? child_rows[0] : 1.0;
                const double right_r = child_rows.size() > 1 ? child_rows[1] : 1.0;
                return right_r * w.hash_build_cost_per_row + left_r * w.hash_probe_cost_per_row +
                       output_rows * w.cpu_tuple_cost;
            } else if constexpr (std::is_same_v<T, opt::SortMergeJoin>) {
                const double left_r = child_rows.size() > 0 ? child_rows[0] : 1.0;
                const double right_r = child_rows.size() > 1 ? child_rows[1] : 1.0;
                return (left_r + right_r) * w.merge_cost_per_row + output_rows * w.cpu_tuple_cost;
            } else if constexpr (std::is_same_v<T, opt::NestedLoopJoin>) {
                const double left_r = child_rows.size() > 0 ? child_rows[0] : 1.0;
                const double right_r = child_rows.size() > 1 ? child_rows[1] : 1.0;
                return left_r * right_r * w.nlj_cost_per_pair + output_rows * w.cpu_tuple_cost;
            } else if constexpr (std::is_same_v<T, opt::HashAggregate>) {
                const double in_rows = child_rows.empty() ? output_rows : child_rows[0];
                return in_rows * w.hash_build_cost_per_row + output_rows * w.cpu_tuple_cost;
            } else if constexpr (std::is_same_v<T, opt::StreamAggregate>) {
                const double in_rows = child_rows.empty() ? output_rows : child_rows[0];
                return in_rows * w.cpu_tuple_cost;
            } else if constexpr (std::is_same_v<T, opt::Sort>) {
                const double in_rows = child_rows.empty() ? output_rows : child_rows[0];
                const double n = std::max(2.0, in_rows);
                return in_rows * std::log2(n) * w.sort_cost_per_cmp;
            }
        },
        op);
}

opt::OptimizeResult OptimizeWithWeights(const opt::Catalog& catalog,
                                        const opt::LogicalPlanNodePtr& logical_plan,
                                        const opt::PropertySet& required_props,
                                        const std::optional<CostWeights>& weights) {
    if (!weights.has_value()) {
        opt::Optimizer optimizer(catalog);
        return optimizer.Optimize(logical_plan, required_props);
    }

    opt::Optimizer optimizer(catalog, opt::OptimizerConfig{
                                          .enable_bushy = true,
                                          .enable_pruning = false,
                                      });
    auto res = optimizer.Optimize(logical_plan, required_props);

    ExtractState extractor{optimizer.GetMemo(), catalog, *weights, {}, {}};
    auto [best_cost, best_plan] = extractor.Extract(res.root_group, required_props);
    if (best_plan) {
        res.best_plan = std::move(best_plan);
        res.total_cost = best_cost;
    }
    return res;
}

}  // namespace vec::calib
