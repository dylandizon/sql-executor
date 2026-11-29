#include "vec/exec/plan_lowering.hpp"

#include <chrono>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <variant>

#include "opt/ir/operators.hpp"
#include "vec/catalog/catalog_bridge.hpp"
#include "vec/exec/join_operators.hpp"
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
        bool ok = inner_->NextChunk(out);
        if (ok && sink_->Metrics()) {
            sink_->Metrics()->actual_rows.fetch_add(out.Size(), std::memory_order_relaxed);
        }
        return ok;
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

std::optional<size_t> FindColPos(const std::vector<opt::ColumnId>& cols, opt::ColumnId target) {
    for (size_t i = 0; i < cols.size(); ++i) {
        if (cols[i] == target) return i;
    }
    return std::nullopt;
}

void ExtractJoinKeys(const opt::ScalarExprPtr& cond, const std::vector<opt::ColumnId>& left_cols,
                     const std::vector<opt::ColumnId>& right_cols,
                     std::vector<size_t>& left_keys, std::vector<size_t>& right_keys,
                     std::vector<opt::ScalarExprPtr>& residuals) {
    if (!cond) return;
    if (const auto* b = std::get_if<opt::LogicalBoolExpr>(&cond->node)) {
        if (b->op == opt::BoolOp::kAnd) {
            ExtractJoinKeys(b->left, left_cols, right_cols, left_keys, right_keys, residuals);
            ExtractJoinKeys(b->right, left_cols, right_cols, left_keys, right_keys, residuals);
            return;
        }
    }
    if (const auto* cmp = std::get_if<opt::ComparisonExpr>(&cond->node)) {
        if (cmp->op == opt::CompOp::kEq) {
            const auto* cl = std::get_if<opt::ColumnRefExpr>(&cmp->left->node);
            const auto* cr = std::get_if<opt::ColumnRefExpr>(&cmp->right->node);
            if (cl && cr) {
                auto ll = FindColPos(left_cols, cl->column_id);
                auto rr = FindColPos(right_cols, cr->column_id);
                if (ll && rr) {
                    left_keys.push_back(*ll);
                    right_keys.push_back(*rr);
                    return;
                }
                auto lr = FindColPos(left_cols, cr->column_id);
                auto rl = FindColPos(right_cols, cl->column_id);
                if (lr && rl) {
                    left_keys.push_back(*lr);
                    right_keys.push_back(*rl);
                    return;
                }
            }
        }
    }
    residuals.push_back(cond);
}

opt::ScalarExprPtr CombineConjuncts(const std::vector<opt::ScalarExprPtr>& exprs) {
    if (exprs.empty()) return nullptr;
    opt::ScalarExprPtr acc = exprs[0];
    for (size_t i = 1; i < exprs.size(); ++i) {
        acc = opt::ScalarExpr::MakeAnd(acc, exprs[i]);
    }
    return acc;
}

std::string ShortOpLabel(const opt::PhysicalPlanNodePtr& node, const opt::Catalog& cat) {
    return std::visit(
        [&](const auto& op) { return opt::OperatorToString(opt::Operator{op}, &cat); }, node->op);
}

LoweredNode LowerRecursive(const opt::PhysicalPlanNodePtr& node, const catalog::Catalog& catalog,
                           const std::unordered_set<opt::ColumnId>& needed_cols,
                           const std::vector<ZoneMapPredicate>& parent_zone_preds,
                           const LoweringHooks& hooks, PlanProfile* profile, int depth) {
    if (!node) {
        throw std::invalid_argument("Cannot lower null PhysicalPlanNodePtr");
    }

    std::shared_ptr<OperatorMetrics> metrics;
    if (profile != nullptr) {
        metrics = std::make_shared<OperatorMetrics>();
        metrics->operator_name = ShortOpLabel(node, catalog.OptCatalog());
        metrics->depth = depth;
        metrics->estimated_rows = node->estimated_rows;
        metrics->estimated_cost = node->cost;
        metrics->simd_backend = expr::ActiveBackend();
        metrics->is_scan = std::holds_alternative<opt::SeqScan>(node->op) ||
                           std::holds_alternative<opt::IndexScan>(node->op);
        profile->nodes.push_back(metrics);
    }

    auto inject_pre_agg = [&](LoweredNode& child) {
        for (const auto& pjf : hooks.post_join_filters) {
            child.pipeline->operators.push_back(
                std::make_unique<CustomFilterOperator>(pjf.fn, child.cols, child.types));
        }
        if (hooks.pre_agg_exprs.empty()) return;
        std::vector<ProjectOperator::ExprOrCustom> items;
        std::vector<opt::ColumnId> out_cols = child.cols;
        items.reserve(child.cols.size() + hooks.pre_agg_exprs.size());
        for (opt::ColumnId c : child.cols) {
            items.push_back({opt::ScalarExpr::MakeCol(c), nullptr, vector::DataType::kInt64});
        }
        for (const auto& pa : hooks.pre_agg_exprs) {
            if (pa.custom_eval) {
                auto fn_copy = pa.custom_eval;
                auto cols_copy = child.cols;
                auto types_copy = child.types;
                items.push_back({nullptr,
                                 [fn_copy, cols_copy, types_copy](const vector::DataChunk& in,
                                                                  vector::ColumnVector& out) {
                                     fn_copy(cols_copy, types_copy, in, out);
                                 },
                                 pa.custom_type});
            } else {
                items.push_back({pa.expr, nullptr, vector::DataType::kInt64});
            }
            out_cols.push_back(pa.col_id);
        }
        auto proj = std::make_unique<ProjectOperator>(child.cols, child.types, std::move(items),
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
                auto scan_src = std::make_unique<SeqScanSource>(
                    tentry.table, std::move(col_indices), out_cols, parent_zone_preds);
                scan_src->SetMetrics(metrics);
                pipe->source = std::move(scan_src);
                return LoweredNode{pipe, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::Filter& op) -> LoweredNode {
                std::vector<ZoneMapPredicate> zone_preds;
                bool child_is_seq_scan = false;
                if (!node->children.empty()) {
                    if (const auto* scan = std::get_if<opt::SeqScan>(&node->children[0]->op)) {
                        child_is_seq_scan = true;
                        ExtractZoneMapPredicates(op.predicate, catalog,
                                                 catalog.FromOptTableId(scan->table_id),
                                                 zone_preds);
                    }
                }
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, zone_preds,
                                            hooks, profile, depth + 1);
                if (child_is_seq_scan && child.pipeline->operators.empty()) {
                    if (auto* seq = dynamic_cast<SeqScanSource*>(child.pipeline->source.get())) {
                        if (seq->SetLateMaterializationFilter(op.predicate, metrics)) {
                            return child;
                        }
                    }
                }
                auto flt = std::make_unique<FilterOperator>(op.predicate, child.cols, child.types);
                flt->SetMetrics(metrics);
                child.pipeline->operators.push_back(std::move(flt));
                return child;
            },
            [&](const opt::Project& op) -> LoweredNode {
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks,
                                            profile, depth + 1);
                auto proj =
                    std::make_unique<ProjectOperator>(child.cols, child.types, op.projections);
                proj->SetMetrics(metrics);
                auto out_cols = proj->OutputColumns();
                auto out_types = proj->OutputTypes();
                child.pipeline->operators.push_back(std::move(proj));
                return LoweredNode{child.pipeline, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::HashAggregate& op) -> LoweredNode {
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks,
                                            profile, depth + 1);
                inject_pre_agg(child);
                auto sink = std::make_shared<HashAggregateSink>(
                    child.cols, child.types, op.group_by_cols, op.agg_exprs);
                sink->SetMetrics(metrics);
                auto out_cols = sink->OutputColumns();
                auto out_types = sink->OutputTypes();
                child.pipeline->sink = sink;

                auto next_pipe = std::make_shared<Pipeline>();
                next_pipe->source = std::make_unique<LazySinkSource>(sink, out_cols, out_types);
                next_pipe->dependencies.push_back(child.pipeline);
                return LoweredNode{next_pipe, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::StreamAggregate& op) -> LoweredNode {
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks,
                                            profile, depth + 1);
                inject_pre_agg(child);
                auto sink = std::make_shared<StreamAggregateSink>(
                    child.cols, child.types, op.group_by_cols, op.agg_exprs);
                sink->SetMetrics(metrics);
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
                auto child = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks,
                                            profile, depth + 1);
                auto sink = std::make_shared<SortSink>(child.cols, child.types, op.sort_keys);
                sink->SetMetrics(metrics);
                child.pipeline->sink = sink;

                auto next_pipe = std::make_shared<Pipeline>();
                next_pipe->source =
                    std::make_unique<LazySinkSource>(sink, child.cols, child.types);
                next_pipe->dependencies.push_back(child.pipeline);
                return LoweredNode{next_pipe, child.cols, child.types};
            },
            [&](const opt::IndexScan& op) -> LoweredNode {
                auto th = catalog.FromOptTableId(op.table_id);
                const auto& tentry = catalog.GetTable(th);
                auto ih = catalog.FromOptIndexId(op.index_id);
                const auto& ientry = catalog.GetIndex(ih);

                size_t key_table_col_idx = 0;
                if (!ientry.key_columns.empty()) {
                    key_table_col_idx = catalog.GetColumn(ientry.key_columns[0]).col_index;
                }

                std::vector<size_t> col_indices;
                std::vector<opt::ColumnId> out_cols;
                std::vector<vector::DataType> out_types;
                for (size_t i = 0; i < tentry.column_handles.size(); ++i) {
                    opt::ColumnId opt_cid = catalog.ToOptColumnId(tentry.column_handles[i]);
                    if (needed_cols.empty() || needed_cols.contains(opt_cid) ||
                        i == key_table_col_idx) {
                        col_indices.push_back(i);
                        out_cols.push_back(opt_cid);
                        out_types.push_back(tentry.table->Schema().columns[i].PhysicalType());
                    }
                }

                auto pipe = std::make_shared<Pipeline>();
                auto idx_src = std::make_unique<IndexScanSource>(
                    tentry.table, ientry.btree, key_table_col_idx, std::move(col_indices),
                    out_cols, op.pushed_predicate);
                idx_src->SetMetrics(metrics);
                pipe->source = std::move(idx_src);
                return LoweredNode{pipe, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::HashJoin& op) -> LoweredNode {
                auto left = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks,
                                           profile, depth + 1);
                auto right = LowerRecursive(node->children.at(1), catalog, needed_cols, {}, hooks,
                                            profile, depth + 1);

                std::vector<size_t> lkeys, rkeys;
                std::vector<opt::ScalarExprPtr> residuals;
                ExtractJoinKeys(op.condition, left.cols, right.cols, lkeys, rkeys, residuals);
                if (lkeys.empty()) {
                    // Fallback to NestedLoopJoin if no equi-keys
                    auto rsink = std::make_shared<MaterializeSink>(right.cols, right.types);
                    right.pipeline->sink = rsink;
                    auto lsrc = std::make_unique<PipelineSourceAdapter>(
                        std::move(left.pipeline->source), std::move(left.pipeline->operators));
                    auto jsrc = std::make_unique<NestedLoopJoinSource>(
                        std::move(lsrc), rsink, op.join_type, op.condition);
                    jsrc->SetMetrics(metrics);
                    auto out_cols = jsrc->OutputColumns();
                    auto out_types = jsrc->OutputTypes();
                    auto pipe = std::make_shared<Pipeline>();
                    pipe->source = std::move(jsrc);
                    pipe->dependencies = left.pipeline->dependencies;
                    pipe->dependencies.push_back(right.pipeline);
                    return LoweredNode{pipe, std::move(out_cols), std::move(out_types)};
                }

                auto bsink = std::make_shared<HashJoinBuildSink>(right.cols, right.types,
                                                                 std::move(rkeys));
                right.pipeline->sink = bsink;

                auto probe_src = std::make_unique<PipelineSourceAdapter>(
                    std::move(left.pipeline->source), std::move(left.pipeline->operators));
                auto jsrc = std::make_unique<HashJoinSource>(
                    std::move(probe_src), bsink, op.join_type, std::move(lkeys),
                    CombineConjuncts(residuals));
                jsrc->SetMetrics(metrics);

                auto out_cols = jsrc->OutputColumns();
                auto out_types = jsrc->OutputTypes();
                auto pipe = std::make_shared<Pipeline>();
                pipe->source = std::move(jsrc);
                pipe->dependencies = left.pipeline->dependencies;
                pipe->dependencies.push_back(right.pipeline);
                return LoweredNode{pipe, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::SortMergeJoin& op) -> LoweredNode {
                auto left = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks,
                                           profile, depth + 1);
                auto right = LowerRecursive(node->children.at(1), catalog, needed_cols, {}, hooks,
                                            profile, depth + 1);

                std::vector<size_t> lkeys, rkeys;
                std::vector<opt::ScalarExprPtr> residuals;
                if (!op.left_keys.empty() && op.left_keys.size() == op.right_keys.size()) {
                    for (size_t i = 0; i < op.left_keys.size(); ++i) {
                        lkeys.push_back(*FindColPos(left.cols, op.left_keys[i]));
                        rkeys.push_back(*FindColPos(right.cols, op.right_keys[i]));
                    }
                    std::vector<size_t> dummy_l, dummy_r;
                    ExtractJoinKeys(op.condition, left.cols, right.cols, dummy_l, dummy_r,
                                    residuals);
                } else {
                    ExtractJoinKeys(op.condition, left.cols, right.cols, lkeys, rkeys, residuals);
                }

                auto rsink = std::make_shared<MaterializeSink>(right.cols, right.types);
                right.pipeline->sink = rsink;

                auto lsrc = std::make_unique<PipelineSourceAdapter>(
                    std::move(left.pipeline->source), std::move(left.pipeline->operators));
                auto jsrc = std::make_unique<SortMergeJoinSource>(
                    std::move(lsrc), rsink, op.join_type, std::move(lkeys), std::move(rkeys),
                    CombineConjuncts(residuals));
                jsrc->SetMetrics(metrics);

                auto out_cols = jsrc->OutputColumns();
                auto out_types = jsrc->OutputTypes();
                auto pipe = std::make_shared<Pipeline>();
                pipe->source = std::move(jsrc);
                pipe->dependencies = left.pipeline->dependencies;
                pipe->dependencies.push_back(right.pipeline);
                return LoweredNode{pipe, std::move(out_cols), std::move(out_types)};
            },
            [&](const opt::NestedLoopJoin& op) -> LoweredNode {
                auto left = LowerRecursive(node->children.at(0), catalog, needed_cols, {}, hooks,
                                           profile, depth + 1);
                auto right = LowerRecursive(node->children.at(1), catalog, needed_cols, {}, hooks,
                                            profile, depth + 1);

                auto rsink = std::make_shared<MaterializeSink>(right.cols, right.types);
                right.pipeline->sink = rsink;

                auto lsrc = std::make_unique<PipelineSourceAdapter>(
                    std::move(left.pipeline->source), std::move(left.pipeline->operators));
                auto jsrc = std::make_unique<NestedLoopJoinSource>(
                    std::move(lsrc), rsink, op.join_type, op.condition);
                jsrc->SetMetrics(metrics);

                auto out_cols = jsrc->OutputColumns();
                auto out_types = jsrc->OutputTypes();
                auto pipe = std::make_shared<Pipeline>();
                pipe->source = std::move(jsrc);
                pipe->dependencies = left.pipeline->dependencies;
                pipe->dependencies.push_back(right.pipeline);
                return LoweredNode{pipe, std::move(out_cols), std::move(out_types)};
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
    for (const auto& pjf : hooks.post_join_filters) {
        needed_cols.insert(pjf.referenced_cols.begin(), pjf.referenced_cols.end());
    }
    for (const auto& pa : hooks.pre_agg_exprs) {
        if (pa.expr) {
            std::set<opt::ColumnId> cols;
            pa.expr->CollectColumns(cols);
            needed_cols.insert(cols.begin(), cols.end());
        }
        needed_cols.insert(pa.referenced_cols.begin(), pa.referenced_cols.end());
    }
    for (const auto& pe : hooks.post_project_exprs) {
        if (pe) {
            std::set<opt::ColumnId> cols;
            pe->CollectColumns(cols);
            needed_cols.insert(cols.begin(), cols.end());
        }
    }

    auto profile = std::make_shared<PlanProfile>();
    auto lowered = LowerRecursive(physical_plan, catalog_, needed_cols, {}, hooks, profile.get(), 0);
    if (hooks.fallback_agg.has_value()) {
        for (const auto& pjf : hooks.post_join_filters) {
            lowered.pipeline->operators.push_back(
                std::make_unique<CustomFilterOperator>(pjf.fn, lowered.cols, lowered.types));
        }
        if (!hooks.pre_agg_exprs.empty()) {
            std::vector<ProjectOperator::ExprOrCustom> items;
            std::vector<opt::ColumnId> out_cols = lowered.cols;
            items.reserve(lowered.cols.size() + hooks.pre_agg_exprs.size());
            for (opt::ColumnId c : lowered.cols) {
                items.push_back({opt::ScalarExpr::MakeCol(c), nullptr, vector::DataType::kInt64});
            }
            for (const auto& pa : hooks.pre_agg_exprs) {
                if (pa.custom_eval) {
                    auto fn_copy = pa.custom_eval;
                    auto cols_copy = lowered.cols;
                    auto types_copy = lowered.types;
                    items.push_back({nullptr,
                                     [fn_copy, cols_copy, types_copy](const vector::DataChunk& in,
                                                                      vector::ColumnVector& out) {
                                         fn_copy(cols_copy, types_copy, in, out);
                                     },
                                     pa.custom_type});
                } else {
                    items.push_back({pa.expr, nullptr, vector::DataType::kInt64});
                }
                out_cols.push_back(pa.col_id);
            }
            auto proj = std::make_unique<ProjectOperator>(lowered.cols, lowered.types,
                                                          std::move(items), std::move(out_cols));
            lowered.cols = proj->OutputColumns();
            lowered.types = proj->OutputTypes();
            lowered.pipeline->operators.push_back(std::move(proj));
        }
        const auto& fa = *hooks.fallback_agg;
        auto sink = std::make_shared<HashAggregateSink>(
            lowered.cols, lowered.types, fa.group_by_cols, fa.agg_exprs);
        lowered.cols = sink->OutputColumns();
        lowered.types = sink->OutputTypes();
        lowered.pipeline->sink = sink;

        auto agg_pipe = std::make_shared<Pipeline>();
        agg_pipe->source = std::make_unique<LazySinkSource>(sink, lowered.cols, lowered.types);
        agg_pipe->dependencies.push_back(lowered.pipeline);
        lowered.pipeline = agg_pipe;

        if (!fa.sort_keys.empty()) {
            auto ssink = std::make_shared<SortSink>(lowered.cols, lowered.types, fa.sort_keys);
            lowered.pipeline->sink = ssink;
            auto sort_pipe = std::make_shared<Pipeline>();
            sort_pipe->source =
                std::make_unique<LazySinkSource>(ssink, lowered.cols, lowered.types);
            sort_pipe->dependencies.push_back(lowered.pipeline);
            lowered.pipeline = sort_pipe;
        }
    }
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
    return LoweredPlan{lowered.pipeline, collector, std::move(profile)};
}

QueryResult ExecutePlan(const catalog::Catalog& catalog,
                        const opt::PhysicalPlanNodePtr& physical_plan,
                        std::optional<size_t> limit,
                        const LoweringHooks& hooks,
                        size_t num_threads,
                        PlanProfile* out_profile) {
    PlanLowerer lowerer(catalog);
    auto lowered = lowerer.Lower(physical_plan, limit, hooks);
    auto t0 = std::chrono::steady_clock::now();
    PipelineExecutor::Execute(lowered.root_pipeline, lowered.collector.get(), num_threads);
    auto dt = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    if (out_profile != nullptr && lowered.profile != nullptr) {
        out_profile->nodes = std::move(lowered.profile->nodes);
        out_profile->total_wall_time_ns = dt;
    }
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
