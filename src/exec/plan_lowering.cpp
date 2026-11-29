#include "vec/exec/plan_lowering.hpp"

#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <variant>

#include "opt/ir/operators.hpp"
#include "vec/catalog/catalog_bridge.hpp"
#include "vec/exec/operators.hpp"

namespace vec::exec {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

/// Wraps a SinkOperator as a SourceOperator for downstream pipelines, materializing
/// the sink's output source only on the first NextChunk() after the upstream pipeline finishes.
class LazySinkSource final : public SourceOperator {
public:
    LazySinkSource(std::shared_ptr<SinkOperator> sink, std::vector<opt::ColumnId> cols,
                   std::vector<vector::DataType> types)
        : sink_(std::move(sink)), cols_(std::move(cols)), types_(std::move(types)) {}

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override { return cols_; }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override { return types_; }

    bool NextChunk(vector::DataChunk& out) override {
        if (!inner_) {
            inner_ = sink_->CreateSource();
            if (!inner_) {
                return false;
            }
        }
        return inner_->NextChunk(out);
    }

private:
    std::shared_ptr<SinkOperator> sink_;
    std::vector<opt::ColumnId> cols_;
    std::vector<vector::DataType> types_;
    std::unique_ptr<SourceOperator> inner_;
};

void CollectReferencedCols(const opt::PhysicalPlanNodePtr& node,
                           std::unordered_set<opt::ColumnId>& out) {
    if (!node) return;
    std::visit(
        Overloaded{
            [&](const opt::SeqScan&) {},
            [&](const opt::IndexScan& op) {
                if (op.pushed_predicate) {
                    std::set<opt::ColumnId> cols;
                    op.pushed_predicate->CollectColumns(cols);
                    out.insert(cols.begin(), cols.end());
                }
            },
            [&](const opt::Filter& op) {
                if (op.predicate) {
                    std::set<opt::ColumnId> cols;
                    op.predicate->CollectColumns(cols);
                    out.insert(cols.begin(), cols.end());
                }
            },
            [&](const opt::Project& op) {
                out.insert(op.projections.begin(), op.projections.end());
            },
            [&](const opt::HashJoin& op) {
                if (op.condition) {
                    std::set<opt::ColumnId> cols;
                    op.condition->CollectColumns(cols);
                    out.insert(cols.begin(), cols.end());
                }
            },
            [&](const opt::SortMergeJoin& op) {
                out.insert(op.left_keys.begin(), op.left_keys.end());
                out.insert(op.right_keys.begin(), op.right_keys.end());
            },
            [&](const opt::NestedLoopJoin& op) {
                if (op.condition) {
                    std::set<opt::ColumnId> cols;
                    op.condition->CollectColumns(cols);
                    out.insert(cols.begin(), cols.end());
                }
            },
            [&](const opt::HashAggregate& op) {
                out.insert(op.group_by_cols.begin(), op.group_by_cols.end());
                for (const auto& a : op.agg_exprs) out.insert(a.input_col);
            },
            [&](const opt::StreamAggregate& op) {
                out.insert(op.group_by_cols.begin(), op.group_by_cols.end());
                for (const auto& a : op.agg_exprs) out.insert(a.input_col);
            },
            [&](const opt::Sort& op) {
                for (const auto& sk : op.sort_keys) out.insert(sk.column_id);
            },
        },
        node->op);
    for (const auto& child : node->children) {
        CollectReferencedCols(child, out);
    }
}

void ExtractZoneMapPredicates(const opt::ScalarExprPtr& expr, const catalog::Catalog& catalog,
                              catalog::TableHandle th, std::vector<ZoneMapPredicate>& out) {
    if (!expr) return;
    if (const auto* b = std::get_if<opt::LogicalBoolExpr>(&expr->node)) {
        if (b->op == opt::BoolOp::kAnd) {
            ExtractZoneMapPredicates(b->left, catalog, th, out);
            ExtractZoneMapPredicates(b->right, catalog, th, out);
        }
        return;
    }
    if (const auto* cmp = std::get_if<opt::ComparisonExpr>(&expr->node)) {
        const auto* col = std::get_if<opt::ColumnRefExpr>(&cmp->left->node);
        const auto* lit = std::get_if<opt::LiteralExpr>(&cmp->right->node);
        if (col != nullptr && lit != nullptr) {
            auto ch = catalog.FromOptColumnId(col->column_id);
            const auto& ce = catalog.GetColumn(ch);
            if (ce.table_handle == th) {
                if (std::holds_alternative<int64_t>(lit->value)) {
                    out.push_back(ZoneMapPredicate{
                        ce.col_index, cmp->op, vector::ScalarValue{std::get<int64_t>(lit->value)}});
                } else if (std::holds_alternative<double>(lit->value)) {
                    out.push_back(ZoneMapPredicate{
                        ce.col_index, cmp->op, vector::ScalarValue{std::get<double>(lit->value)}});
                }
            }
        }
    }
}

struct LoweredNode {
    std::shared_ptr<Pipeline> pipeline;
    std::vector<opt::ColumnId> cols;
    std::vector<vector::DataType> types;
};

LoweredNode LowerRecursive(const opt::PhysicalPlanNodePtr& node, const catalog::Catalog& catalog,
                           const std::unordered_set<opt::ColumnId>& needed_cols,
                           const std::vector<ZoneMapPredicate>& parent_zone_preds,
                           const LoweringHooks& hooks) {
    if (!node) {
        throw std::invalid_argument("Cannot lower null PhysicalPlanNodePtr");
    }

    auto inject_pre_agg = [&](LoweredNode& child) {
        if (hooks.pre_agg_exprs.empty()) return;
        std::vector<opt::ScalarExprPtr> exprs;
        std::vector<opt::ColumnId> out_cols = child.cols;
        exprs.reserve(child.cols.size() + hooks.pre_agg_exprs.size());
        for (opt::ColumnId c : child.cols) {
            exprs.push_back(opt::ScalarExpr::MakeCol(c));
        }
        for (const auto& pa : hooks.pre_agg_exprs) {
            exprs.push_back(pa.expr);
            out_cols.push_back(pa.col_id);
        }
        auto proj = std::make_unique<ProjectOperator>(child.cols, child.types, std::move(exprs),
                                                      std::move(out_cols));
        child.cols = proj->OutputColumns();
        child.types = proj->OutputTypes();
        child.pipeline->operators.push_back(std::move(proj));
    };

    return std::visit(
        Overloaded{
            [&](const opt::SeqScan& op) -> LoweredNode {
                auto th = catalog.FromOptTableId(op.table_id);
                const auto& tentry = catalog.GetTable(th);

                std::vector<size_t> col_indices;
                std::vector<opt::ColumnId> out_cols;
                std::vector<vector::DataType> out_types;

                for (size_t i = 0; i < tentry.column_handles.size(); ++i) {
                    opt::ColumnId opt_cid = catalog.ToOptColumnId(tentry.column_handles[i]);
                    if (needed_cols.empty() || needed_cols.contains(opt_cid)) {
                        col_indices.push_back(i);
                        out_cols.push_back(opt_cid);
                        out_types.push_back(tentry.table->Schema().columns[i].PhysicalType());
                    }
                }
                // Fallback if no columns were referenced (e.g., COUNT(*) with no column refs)
                if (col_indices.empty() && !tentry.column_handles.empty()) {
                    col_indices.push_back(0);
                    out_cols.push_back(catalog.ToOptColumnId(tentry.column_handles[0]));
                    out_types.push_back(tentry.table->Schema().columns[0].PhysicalType());
                }

                auto pipe = std::make_shared<Pipeline>();
                pipe->source = std::make_unique<SeqScanSource>(
                    tentry.table, std::move(col_indices), out_cols, parent_zone_preds);
                return LoweredNode{pipe, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::Filter& op) -> LoweredNode {
                std::vector<ZoneMapPredicate> zone_preds;
                if (!node->children.empty()) {
                    if (const auto* scan = std::get_if<opt::SeqScan>(&node->children[0]->op)) {
                        ExtractZoneMapPredicates(op.predicate, catalog,
                                                 catalog.FromOptTableId(scan->table_id),
                                                 zone_preds);
                    }
                }
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, zone_preds, hooks);
                child.pipeline->operators.push_back(
                    std::make_unique<FilterOperator>(op.predicate, child.cols, child.types));
                return child;
            },
            [&](const opt::Project& op) -> LoweredNode {
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks);
                auto proj =
                    std::make_unique<ProjectOperator>(child.cols, child.types, op.projections);
                auto out_cols = proj->OutputColumns();
                auto out_types = proj->OutputTypes();
                child.pipeline->operators.push_back(std::move(proj));
                return LoweredNode{child.pipeline, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::HashAggregate& op) -> LoweredNode {
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks);
                inject_pre_agg(child);
                auto sink = std::make_shared<HashAggregateSink>(
                    child.cols, child.types, op.group_by_cols, op.agg_exprs);
                auto out_cols = sink->OutputColumns();
                auto out_types = sink->OutputTypes();
                child.pipeline->sink = sink;

                auto next_pipe = std::make_shared<Pipeline>();
                next_pipe->source = std::make_unique<LazySinkSource>(sink, out_cols, out_types);
                next_pipe->dependencies.push_back(child.pipeline);
                return LoweredNode{next_pipe, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::StreamAggregate& op) -> LoweredNode {
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks);
                inject_pre_agg(child);
                auto sink = std::make_shared<StreamAggregateSink>(
                    child.cols, child.types, op.group_by_cols, op.agg_exprs);
                // Match output cols/types from HashAggregateSink logic
                std::vector<opt::ColumnId> out_cols = op.group_by_cols;
                std::vector<vector::DataType> out_types;
                for (opt::ColumnId g : op.group_by_cols) {
                    for (size_t i = 0; i < child.cols.size(); ++i) {
                        if (child.cols[i] == g) {
                            out_types.push_back(child.types[i]);
                            break;
                        }
                    }
                }
                for (const auto& a : op.agg_exprs) {
                    out_cols.push_back(a.output_col);
                    vector::DataType in_t = vector::DataType::kInt64;
                    for (size_t i = 0; i < child.cols.size(); ++i) {
                        if (child.cols[i] == a.input_col) {
                            in_t = child.types[i];
                            break;
                        }
                    }
                    if (a.func == opt::AggFuncType::kCount) {
                        out_types.push_back(vector::DataType::kInt64);
                    } else if (a.func == opt::AggFuncType::kAvg) {
                        out_types.push_back(vector::DataType::kFloat64);
                    } else {
                        out_types.push_back(in_t);
                    }
                }

                child.pipeline->sink = sink;
                auto next_pipe = std::make_shared<Pipeline>();
                next_pipe->source = std::make_unique<LazySinkSource>(sink, out_cols, out_types);
                next_pipe->dependencies.push_back(child.pipeline);
                return LoweredNode{next_pipe, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::Sort& op) -> LoweredNode {
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks);
                auto sink = std::make_shared<SortSink>(child.cols, child.types, op.sort_keys);
                child.pipeline->sink = sink;

                auto next_pipe = std::make_shared<Pipeline>();
                next_pipe->source =
                    std::make_unique<LazySinkSource>(sink, child.cols, child.types);
                next_pipe->dependencies.push_back(child.pipeline);
                return LoweredNode{next_pipe, child.cols, child.types};
            },
            [&](const opt::IndexScan&) -> LoweredNode {
                throw std::runtime_error("IndexScan lowering is scheduled for Milestone 7");
            },
            [&](const opt::HashJoin&) -> LoweredNode {
                throw std::runtime_error("HashJoin lowering is scheduled for Milestone 7");
            },
            [&](const opt::SortMergeJoin&) -> LoweredNode {
                throw std::runtime_error("SortMergeJoin lowering is scheduled for Milestone 7");
            },
            [&](const opt::NestedLoopJoin&) -> LoweredNode {
                throw std::runtime_error("NestedLoopJoin lowering is scheduled for Milestone 7");
            },
        },
        node->op);
}

void FormatLogicalNode(const opt::LogicalPlanNodePtr& node, const opt::Catalog& catalog, int indent,
                       std::ostringstream& out) {
    if (!node) return;
    out << std::string(static_cast<size_t>(indent) * 2, ' ');
    std::visit(
        Overloaded{
            [&](const opt::LogicalScan& op) {
                out << "LogicalScan(" << catalog.GetTable(op.table_id).name << ")";
            },
            [&](const opt::LogicalFilter& op) {
                out << "LogicalFilter(" << (op.predicate ? op.predicate->ToString(&catalog) : "true")
                    << ")";
            },
            [&](const opt::LogicalProject& op) {
                out << "LogicalProject([";
                for (size_t i = 0; i < op.projections.size(); ++i) {
                    if (i > 0) out << ", ";
                    out << catalog.GetQualifiedColumnName(op.projections[i]);
                }
                out << "])";
            },
            [&](const opt::LogicalJoin& op) {
                out << "LogicalJoin("
                    << (op.join_type == opt::JoinType::kInner ? "INNER" : "LEFT") << ")";
            },
            [&](const opt::LogicalAggregate& op) {
                out << "LogicalAggregate(groups=" << op.group_by_cols.size()
                    << ", aggs=" << op.agg_exprs.size() << ")";
            },
        },
        node->op);
    out << "\n";
    for (const auto& c : node->children) {
        FormatLogicalNode(c, catalog, indent + 1, out);
    }
}

}  // namespace

PlanLowerer::LoweredPlan PlanLowerer::Lower(const opt::PhysicalPlanNodePtr& physical_plan,
                                            std::optional<size_t> limit,
                                            const LoweringHooks& hooks) const {
    std::unordered_set<opt::ColumnId> needed_cols;
    CollectReferencedCols(physical_plan, needed_cols);
    for (const auto& pa : hooks.pre_agg_exprs) {
        if (pa.expr) {
            std::set<opt::ColumnId> cols;
            pa.expr->CollectColumns(cols);
            needed_cols.insert(cols.begin(), cols.end());
        }
    }
    for (const auto& pe : hooks.post_project_exprs) {
        if (pe) {
            std::set<opt::ColumnId> cols;
            pe->CollectColumns(cols);
            needed_cols.insert(cols.begin(), cols.end());
        }
    }

    auto lowered = LowerRecursive(physical_plan, catalog_, needed_cols, {}, hooks);
    if (hooks.having_pred) {
        lowered.pipeline->operators.push_back(
            std::make_unique<FilterOperator>(hooks.having_pred, lowered.cols, lowered.types));
    }
    if (!hooks.post_project_exprs.empty()) {
        auto proj = std::make_unique<ProjectOperator>(
            lowered.cols, lowered.types, hooks.post_project_exprs, hooks.post_project_col_ids);
        lowered.cols = proj->OutputColumns();
        lowered.types = proj->OutputTypes();
        lowered.pipeline->operators.push_back(std::move(proj));
    }

    auto collector =
        std::make_shared<ResultCollectorSink>(lowered.cols, lowered.types, limit);
    lowered.pipeline->sink = collector;
    return LoweredPlan{lowered.pipeline, collector};
}

QueryResult ExecutePlan(const catalog::Catalog& catalog,
                        const opt::PhysicalPlanNodePtr& physical_plan,
                        std::optional<size_t> limit,
                        const LoweringHooks& hooks) {
    PlanLowerer lowerer(catalog);
    auto lowered = lowerer.Lower(physical_plan, limit, hooks);
    PipelineExecutor::Execute(lowered.root_pipeline, lowered.collector.get());
    return lowered.collector->TakeResult();
}

std::string ExplainPlan(const catalog::Catalog& catalog,
                        const opt::LogicalPlanNodePtr& logical_plan,
                        const opt::PhysicalPlanNodePtr& physical_plan) {
    std::ostringstream out;
    out << "== Logical Plan ==\n";
    FormatLogicalNode(logical_plan, catalog.OptCatalog(), 0, out);
    out << "== Physical Plan ==\n";
    out << catalog::FormatPhysicalPlan(physical_plan, &catalog.OptCatalog());
    return out.str();
}

}  // namespace vec::exec
