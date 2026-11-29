#include "vec/exec/operators.hpp"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <unordered_map>

#include "vec/expr/simd_ops.hpp"
#include "vec/storage/stats.hpp"

namespace vec::exec {

namespace {

size_t FindColIndex(const std::vector<opt::ColumnId>& cols, opt::ColumnId target) {
    for (size_t i = 0; i < cols.size(); ++i) {
        if (cols[i] == target) {
            return i;
        }
    }
    throw std::runtime_error("ColumnId not found in operator input schema");
}

uint64_t HashScalarValue(const vector::ScalarValue& val) noexcept {
    if (std::holds_alternative<std::monostate>(val)) {
        return 0x9e3779b97f4a7c15ULL;
    }
    if (std::holds_alternative<int64_t>(val)) {
        return storage::HyperLogLog::HashInt64(std::get<int64_t>(val));
    }
    if (std::holds_alternative<double>(val)) {
        return storage::HyperLogLog::HashFloat64(std::get<double>(val));
    }
    if (std::holds_alternative<bool>(val)) {
        return storage::HyperLogLog::HashInt64(std::get<bool>(val) ? 1 : 0);
    }
    return storage::HyperLogLog::HashString(std::get<vector::StringView>(val).ToStringView());
}

bool ScalarValuesEqual(const vector::ScalarValue& a, const vector::ScalarValue& b) noexcept {
    if (a.index() != b.index()) {
        return false;
    }
    if (std::holds_alternative<std::monostate>(a)) {
        return true;  // NULL == NULL for GROUP BY
    }
    if (std::holds_alternative<int64_t>(a)) {
        return std::get<int64_t>(a) == std::get<int64_t>(b);
    }
    if (std::holds_alternative<double>(a)) {
        return std::get<double>(a) == std::get<double>(b);
    }
    if (std::holds_alternative<bool>(a)) {
        return std::get<bool>(a) == std::get<bool>(b);
    }
    return std::get<vector::StringView>(a) == std::get<vector::StringView>(b);
}

int CompareScalarValues(const vector::ScalarValue& a, const vector::ScalarValue& b) noexcept {
    const bool a_null = std::holds_alternative<std::monostate>(a);
    const bool b_null = std::holds_alternative<std::monostate>(b);
    if (a_null && b_null) return 0;
    if (a_null) return 1;   // NULLS LAST
    if (b_null) return -1;  // NULLS LAST

    if (std::holds_alternative<int64_t>(a)) {
        const auto va = std::get<int64_t>(a);
        const auto vb = std::get<int64_t>(b);
        return (va < vb) ? -1 : (va > vb ? 1 : 0);
    }
    if (std::holds_alternative<double>(a)) {
        const auto va = std::get<double>(a);
        const auto vb = std::get<double>(b);
        return (va < vb) ? -1 : (va > vb ? 1 : 0);
    }
    if (std::holds_alternative<bool>(a)) {
        const auto va = std::get<bool>(a);
        const auto vb = std::get<bool>(b);
        return (va == vb) ? 0 : (va ? 1 : -1);
    }
    const auto cmp = std::get<vector::StringView>(a) <=> std::get<vector::StringView>(b);
    if (cmp < 0) return -1;
    if (cmp > 0) return 1;
    return 0;
}

vector::ScalarValue PersistScalarString(const vector::ScalarValue& v,
                                        std::pmr::memory_resource* arena) {
    if (std::holds_alternative<vector::StringView>(v)) {
        return vector::StringView::FromString(std::get<vector::StringView>(v).ToStringView(),
                                              arena);
    }
    return v;
}

vector::DataType AggOutputType(opt::AggFuncType func, vector::DataType input_type) noexcept {
    switch (func) {
        case opt::AggFuncType::kCount:
            return vector::DataType::kInt64;
        case opt::AggFuncType::kAvg:
            return vector::DataType::kFloat64;
        case opt::AggFuncType::kSum:
        case opt::AggFuncType::kMin:
        case opt::AggFuncType::kMax:
            return input_type;
    }
    return input_type;
}

template <typename StateT>
void UpdateAggState(StateT& st, opt::AggFuncType func, vector::DataType type,
                    const vector::ScalarValue& val) noexcept {
    if (std::holds_alternative<std::monostate>(val)) {
        return;
    }
    ++st.count;
    if (func == opt::AggFuncType::kCount) {
        return;
    }

    if (type == vector::DataType::kInt64) {
        const int64_t v = std::get<int64_t>(val);
        if (!st.has_val) {
            st.has_val = true;
            st.sum_i64 = v;
            st.sum_f64 = static_cast<double>(v);
            st.min_i64 = v;
            st.max_i64 = v;
        } else {
            st.sum_i64 += v;
            st.sum_f64 += static_cast<double>(v);
            st.min_i64 = std::min(st.min_i64, v);
            st.max_i64 = std::max(st.max_i64, v);
        }
    } else if (type == vector::DataType::kFloat64) {
        const double v = std::get<double>(val);
        if (!st.has_val) {
            st.has_val = true;
            st.sum_f64 = v;
            st.min_f64 = v;
            st.max_f64 = v;
        } else {
            st.sum_f64 += v;
            st.min_f64 = std::min(st.min_f64, v);
            st.max_f64 = std::max(st.max_f64, v);
        }
    }
}

template <typename StateT>
vector::ScalarValue FinalizeAggState(const StateT& st, opt::AggFuncType func,
                                      vector::DataType type) noexcept {
    if (func == opt::AggFuncType::kCount) {
        return st.count;
    }
    if (!st.has_val) {
        return std::monostate{};
    }
    switch (func) {
        case opt::AggFuncType::kSum:
            return (type == vector::DataType::kInt64) ? vector::ScalarValue{st.sum_i64}
                                                      : vector::ScalarValue{st.sum_f64};
        case opt::AggFuncType::kMin:
            return (type == vector::DataType::kInt64) ? vector::ScalarValue{st.min_i64}
                                                      : vector::ScalarValue{st.min_f64};
        case opt::AggFuncType::kMax:
            return (type == vector::DataType::kInt64) ? vector::ScalarValue{st.max_i64}
                                                      : vector::ScalarValue{st.max_f64};
        case opt::AggFuncType::kAvg:
            return st.sum_f64 / static_cast<double>(st.count);
        case opt::AggFuncType::kCount:
            return st.count;
    }
    return std::monostate{};
}

/// Generic SourceOperator streaming materialized rows.
class MaterializedRowsSource final : public SourceOperator {
public:
    MaterializedRowsSource(std::vector<opt::ColumnId> cols, std::vector<vector::DataType> types,
                           std::vector<std::vector<vector::ScalarValue>> rows,
                           std::shared_ptr<std::pmr::monotonic_buffer_resource> arena,
                           std::vector<std::shared_ptr<std::pmr::monotonic_buffer_resource>> extra = {})
        : cols_(std::move(cols)),
          types_(std::move(types)),
          rows_(std::move(rows)),
          arena_(std::move(arena)),
          extra_arenas_(std::move(extra)) {}

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override { return cols_; }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override { return types_; }

    bool NextChunk(vector::DataChunk& out) override {
        if (cursor_ >= rows_.size()) {
            return false;
        }
        const size_t n = std::min(vector::kVectorSize, rows_.size() - cursor_);
        out.Reset();
        for (size_t r = 0; r < n; ++r) {
            for (size_t c = 0; c < cols_.size(); ++c) {
                out.Column(c).SetValue(r, rows_[cursor_ + r][c]);
            }
        }
        out.SetCardinality(n);
        cursor_ += n;
        return true;
    }

private:
    std::vector<opt::ColumnId> cols_;
    std::vector<vector::DataType> types_;
    std::vector<std::vector<vector::ScalarValue>> rows_;
    std::shared_ptr<std::pmr::monotonic_buffer_resource> arena_;
    std::vector<std::shared_ptr<std::pmr::monotonic_buffer_resource>> extra_arenas_;
    size_t cursor_{0};
};

}  // namespace

// ============================================================================
// SeqScanSource
// ============================================================================

SeqScanSource::SeqScanSource(std::shared_ptr<storage::Table> table,
                             std::vector<size_t> col_indices,
                             std::vector<opt::ColumnId> output_cols,
                             std::vector<ZoneMapPredicate> zone_predicates,
                             std::shared_ptr<MorselState> shared_state)
    : table_(std::move(table)),
      col_indices_(std::move(col_indices)),
      output_cols_(std::move(output_cols)),
      zone_predicates_(std::move(zone_predicates)),
      morsel_state_(shared_state ? std::move(shared_state) : std::make_shared<MorselState>()) {
    output_types_.reserve(col_indices_.size());
    for (size_t idx : col_indices_) {
        output_types_.push_back(table_->Schema().columns.at(idx).PhysicalType());
    }
    morsels_per_rg_ = (storage::kRowGroupSize + kMorselRows - 1) / kMorselRows;
    total_morsels_ = table_->RowGroupCount() * morsels_per_rg_;
}

std::unique_ptr<SourceOperator> SeqScanSource::CreateWorkerSource() {
    auto w = std::make_unique<SeqScanSource>(table_, col_indices_, output_cols_, zone_predicates_,
                                             morsel_state_);
    w->SetMetrics(metrics_);
    if (late_pred_) {
        w->SetLateMaterializationFilter(late_pred_, filter_metrics_);
    }
    return w;
}

bool SeqScanSource::CanPruneRowGroup(const storage::RowGroup& rg) const noexcept {
    for (const auto& zp : zone_predicates_) {
        const auto& zm = rg.Column(zp.table_col_idx).zone_map;
        if (!zm.has_min_max) {
            return true;  // All nulls -> comparison cannot be true
        }
        if (std::holds_alternative<int64_t>(zp.literal)) {
            const int64_t v = std::get<int64_t>(zp.literal);
            switch (zp.op) {
                case opt::CompOp::kEq:
                    if (!zm.MayContainInt64Range(v, v)) return true;
                    break;
                case opt::CompOp::kLt:
                    if (zm.min_i64 >= v) return true;
                    break;
                case opt::CompOp::kLe:
                    if (zm.min_i64 > v) return true;
                    break;
                case opt::CompOp::kGt:
                    if (zm.max_i64 <= v) return true;
                    break;
                case opt::CompOp::kGe:
                    if (zm.max_i64 < v) return true;
                    break;
                case opt::CompOp::kNe:
                    if (zm.min_i64 == v && zm.max_i64 == v && zm.null_count == 0) return true;
                    break;
            }
        } else if (std::holds_alternative<double>(zp.literal)) {
            const double v = std::get<double>(zp.literal);
            switch (zp.op) {
                case opt::CompOp::kEq:
                    if (!zm.MayContainFloat64Range(v, v)) return true;
                    break;
                case opt::CompOp::kLt:
                    if (zm.min_f64 >= v) return true;
                    break;
                case opt::CompOp::kLe:
                    if (zm.min_f64 > v) return true;
                    break;
                case opt::CompOp::kGt:
                    if (zm.max_f64 <= v) return true;
                    break;
                case opt::CompOp::kGe:
                    if (zm.max_f64 < v) return true;
                    break;
                case opt::CompOp::kNe:
                    if (zm.min_f64 == v && zm.max_f64 == v && zm.null_count == 0) return true;
                    break;
            }
        }
    }
    return false;
}

bool SeqScanSource::AdvanceMorsel() {
    while (true) {
        const size_t m = morsel_state_->next_morsel.fetch_add(1, std::memory_order_relaxed);
        if (m >= total_morsels_) {
            return false;
        }
        const size_t rg_idx = m / morsels_per_rg_;
        const size_t local_m = m % morsels_per_rg_;
        const auto& rg = table_->GetRowGroup(rg_idx);
        const size_t start = local_m * kMorselRows;
        if (start >= rg.RowCount()) {
            continue;
        }
        if (CanPruneRowGroup(rg)) {
            if (local_m == 0) {
                morsel_state_->row_groups_skipped.fetch_add(1, std::memory_order_relaxed);
                if (metrics_) {
                    metrics_->row_groups_skipped.fetch_add(1, std::memory_order_relaxed);
                }
            }
            continue;
        }
        if (metrics_) {
            metrics_->morsels_processed.fetch_add(1, std::memory_order_relaxed);
        }
        cur_rg_ = rg_idx;
        cur_row_ = start;
        cur_morsel_end_ = std::min(start + kMorselRows, rg.RowCount());
        return true;
    }
}

namespace {

void CollectPredicateColumns(const opt::ScalarExprPtr& expr, std::vector<opt::ColumnId>& out) {
    if (!expr) return;
    std::visit(
        [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, opt::ColumnRefExpr>) {
                if (std::find(out.begin(), out.end(), node.column_id) == out.end()) {
                    out.push_back(node.column_id);
                }
            } else if constexpr (std::is_same_v<T, opt::ComparisonExpr>) {
                CollectPredicateColumns(node.left, out);
                CollectPredicateColumns(node.right, out);
            } else if constexpr (std::is_same_v<T, opt::LogicalBoolExpr>) {
                CollectPredicateColumns(node.left, out);
                CollectPredicateColumns(node.right, out);
            } else if constexpr (std::is_same_v<T, opt::BinaryArithExpr>) {
                CollectPredicateColumns(node.left, out);
                CollectPredicateColumns(node.right, out);
            } else if constexpr (std::is_same_v<T, opt::IsNullExpr>) {
                CollectPredicateColumns(node.child, out);
            }
        },
        expr->node);
}

}  // namespace

bool SeqScanSource::SetLateMaterializationFilter(
    opt::ScalarExprPtr predicate, std::shared_ptr<OperatorMetrics> filter_metrics) {
    if (!predicate) return false;
    std::vector<opt::ColumnId> ref_cols;
    CollectPredicateColumns(predicate, ref_cols);
    if (ref_cols.empty()) return false;

    std::vector<size_t> p_pos;
    std::vector<size_t> p_col_idx;
    std::vector<size_t> pay_pos;
    std::vector<opt::ColumnId> pred_schema_cols;
    std::vector<vector::DataType> pred_schema_types;

    for (size_t pos = 0; pos < output_cols_.size(); ++pos) {
        const bool in_pred =
            std::find(ref_cols.begin(), ref_cols.end(), output_cols_[pos]) != ref_cols.end();
        if (in_pred) {
            p_pos.push_back(pos);
            p_col_idx.push_back(col_indices_[pos]);
            pred_schema_cols.push_back(output_cols_[pos]);
            pred_schema_types.push_back(output_types_[pos]);
        } else {
            pay_pos.push_back(pos);
        }
    }

    // Only beneficial when there are payload columns to defer, and all predicate cols exist
    if (pay_pos.empty() || pred_schema_cols.size() != ref_cols.size()) {
        return false;
    }

    late_pred_ = std::move(predicate);
    filter_metrics_ = std::move(filter_metrics);
    pred_positions_ = std::move(p_pos);
    pred_col_indices_ = std::move(p_col_idx);
    payload_positions_ = std::move(pay_pos);
    late_eval_ = std::make_unique<expr::ExprEvaluator>(
        expr::CompiledExpr::Compile(late_pred_, pred_schema_cols, pred_schema_types));
    pred_chunk_.Initialize(pred_schema_types);
    return true;
}

bool SeqScanSource::NextChunk(vector::DataChunk& out) {
    while (true) {
        if (cur_row_ >= cur_morsel_end_) {
            if (!AdvanceMorsel()) {
                return false;
            }
        }
        const auto& rg = table_->GetRowGroup(cur_rg_);
        const size_t n = std::min(vector::kVectorSize, cur_morsel_end_ - cur_row_);

        if (!late_eval_) {
            rg.ReadChunk(cur_row_, n, col_indices_, out);
            cur_row_ += n;
            return true;
        }

        // Late materialization path: read & evaluate predicate columns first
        pred_chunk_.Reset();
        rg.ReadChunk(cur_row_, n, pred_col_indices_, pred_chunk_);

        const auto ft0 = filter_metrics_ ? std::chrono::steady_clock::now()
                                         : std::chrono::steady_clock::time_point{};
        const size_t matched = late_eval_->EvaluateFilter(pred_chunk_, late_sel_);
        if (filter_metrics_) {
            const auto ft1 = std::chrono::steady_clock::now();
            filter_metrics_->actual_rows.fetch_add(matched, std::memory_order_relaxed);
            filter_metrics_->wall_time_ns.fetch_add(
                static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(ft1 - ft0).count()),
                std::memory_order_relaxed);
        }

        if (matched == 0) {
            if (metrics_) {
                metrics_->actual_rows.fetch_add(n, std::memory_order_relaxed);
            }
            cur_row_ += n;
            continue;
        }
        if (metrics_ && n > matched) {
            metrics_->actual_rows.fetch_add(n - matched, std::memory_order_relaxed);
        }

        // Copy matching rows from already-read predicate columns
        for (size_t i = 0; i < pred_positions_.size(); ++i) {
            pred_chunk_.Column(i).CopyTo(out.Column(pred_positions_[i]), &late_sel_, matched);
        }
        // Materialize payload columns ONLY for matching row indices
        for (size_t pos : payload_positions_) {
            rg.ReadSelectedColumn(cur_row_, col_indices_[pos], late_sel_, matched,
                                  out.Column(pos));
        }
        out.SetCardinality(matched);
        cur_row_ += n;
        return true;
    }
}

// ============================================================================
// FilterOperator
// ============================================================================

FilterOperator::FilterOperator(const opt::ScalarExprPtr& predicate,
                               std::vector<opt::ColumnId> schema_cols,
                               std::vector<vector::DataType> schema_types)
    : predicate_(predicate),
      schema_cols_(std::move(schema_cols)),
      schema_types_(std::move(schema_types)),
      evaluator_(expr::CompiledExpr::Compile(predicate, schema_cols_, schema_types_)) {}

std::unique_ptr<PushOperator> FilterOperator::Clone() const {
    auto c = std::make_unique<FilterOperator>(predicate_, schema_cols_, schema_types_);
    c->SetMetrics(metrics_);
    return c;
}

void FilterOperator::Execute(vector::DataChunk& input, vector::DataChunk& output) {
    const size_t matched = evaluator_.EvaluateFilter(input, sel_);
    if (matched == 0) {
        output.Reset();
        return;
    }
    // Copy/compact selected rows into output so output is clean FLAT
    for (size_t c = 0; c < input.ColumnCount(); ++c) {
        input.Column(c).CopyTo(output.Column(c), &sel_, matched);
    }
    output.SetCardinality(matched);
}

CustomFilterOperator::CustomFilterOperator(FilterFn fn, std::vector<opt::ColumnId> schema_cols,
                                           std::vector<vector::DataType> schema_types)
    : fn_(std::move(fn)),
      schema_cols_(std::move(schema_cols)),
      schema_types_(std::move(schema_types)) {}

std::unique_ptr<PushOperator> CustomFilterOperator::Clone() const {
    auto c = std::make_unique<CustomFilterOperator>(fn_, schema_cols_, schema_types_);
    c->SetMetrics(metrics_);
    return c;
}

void CustomFilterOperator::Execute(vector::DataChunk& input, vector::DataChunk& output) {
    input.Flatten();
    const size_t matched = fn_(schema_cols_, schema_types_, input, sel_);
    if (matched == 0) {
        output.Reset();
        return;
    }
    for (size_t c = 0; c < input.ColumnCount(); ++c) {
        input.Column(c).CopyTo(output.Column(c), &sel_, matched);
    }
    output.SetCardinality(matched);
}

// ============================================================================
// ProjectOperator
// ============================================================================

ProjectOperator::ProjectOperator(std::vector<opt::ColumnId> input_cols,
                                 std::vector<vector::DataType> input_types,
                                 std::vector<opt::ColumnId> projected_cols)
    : input_cols_(std::move(input_cols)),
      input_types_(std::move(input_types)),
      output_cols_(std::move(projected_cols)),
      is_expr_mode_(false) {
    passthrough_indices_.reserve(output_cols_.size());
    output_types_.reserve(output_cols_.size());
    for (opt::ColumnId cid : output_cols_) {
        const size_t idx = FindColIndex(input_cols_, cid);
        passthrough_indices_.push_back(idx);
        output_types_.push_back(input_types_[idx]);
    }
}

ProjectOperator::ProjectOperator(std::vector<opt::ColumnId> input_cols,
                                 std::vector<vector::DataType> input_types,
                                 std::vector<opt::ScalarExprPtr> exprs,
                                 std::vector<opt::ColumnId> output_cols)
    : input_cols_(std::move(input_cols)),
      input_types_(std::move(input_types)),
      output_cols_(std::move(output_cols)),
      is_expr_mode_(true) {
    output_types_.reserve(exprs.size());
    expr_evaluators_.reserve(exprs.size());
    custom_fns_.resize(exprs.size());
    items_.reserve(exprs.size());
    for (const auto& e : exprs) {
        items_.push_back({e, nullptr, vector::DataType::kFloat64});
        auto compiled = expr::CompiledExpr::Compile(e, input_cols_, input_types_);
        output_types_.push_back(compiled.ResultType());
        expr_evaluators_.emplace_back(std::in_place, std::move(compiled));
    }
}

ProjectOperator::ProjectOperator(std::vector<opt::ColumnId> input_cols,
                                 std::vector<vector::DataType> input_types,
                                 std::vector<ExprOrCustom> items,
                                 std::vector<opt::ColumnId> output_cols)
    : input_cols_(std::move(input_cols)),
      input_types_(std::move(input_types)),
      output_cols_(std::move(output_cols)),
      items_(std::move(items)),
      is_expr_mode_(true) {
    output_types_.reserve(items_.size());
    expr_evaluators_.reserve(items_.size());
    custom_fns_.reserve(items_.size());
    for (auto& item : items_) {
        if (item.custom_fn) {
            output_types_.push_back(item.custom_type);
            expr_evaluators_.push_back(std::nullopt);
            custom_fns_.push_back(item.custom_fn);
        } else {
            auto compiled = expr::CompiledExpr::Compile(item.expr, input_cols_, input_types_);
            output_types_.push_back(compiled.ResultType());
            expr_evaluators_.emplace_back(std::in_place, std::move(compiled));
            custom_fns_.push_back(nullptr);
        }
    }
}

std::unique_ptr<PushOperator> ProjectOperator::Clone() const {
    std::unique_ptr<PushOperator> c;
    if (!is_expr_mode_) {
        c = std::make_unique<ProjectOperator>(input_cols_, input_types_, output_cols_);
    } else {
        c = std::make_unique<ProjectOperator>(input_cols_, input_types_, items_, output_cols_);
    }
    c->SetMetrics(metrics_);
    return c;
}

void ProjectOperator::Execute(vector::DataChunk& input, vector::DataChunk& output) {
    if (input.Empty()) {
        output.Reset();
        return;
    }
    if (!is_expr_mode_) {
        const vector::SelectionVector* sel = input.HasSelection() ? &input.Selection() : nullptr;
        for (size_t i = 0; i < passthrough_indices_.size(); ++i) {
            input.Column(passthrough_indices_[i]).CopyTo(output.Column(i), sel, input.Size());
        }
        output.SetCardinality(input.Size());
    } else {
        input.Flatten();
        for (size_t i = 0; i < expr_evaluators_.size(); ++i) {
            if (custom_fns_[i]) {
                custom_fns_[i](input, output.Column(i));
            } else {
                expr_evaluators_[i]->Evaluate(input, output.Column(i));
            }
        }
        output.SetCardinality(input.Size());
    }
}

// ============================================================================
// HashAggregateSink
// ============================================================================

HashAggregateSink::HashAggregateSink(std::vector<opt::ColumnId> input_cols,
                                     std::vector<vector::DataType> input_types,
                                     std::vector<opt::ColumnId> group_by_cols,
                                     std::vector<opt::AggExpr> agg_exprs)
    : input_cols_(std::move(input_cols)),
      input_types_(std::move(input_types)),
      group_by_cols_(std::move(group_by_cols)),
      agg_exprs_(std::move(agg_exprs)),
      string_arena_(std::make_shared<std::pmr::monotonic_buffer_resource>(64 * 1024)) {
    for (opt::ColumnId g : group_by_cols_) {
        const size_t idx = FindColIndex(input_cols_, g);
        group_col_indices_.push_back(idx);
        output_cols_.push_back(g);
        output_types_.push_back(input_types_[idx]);
    }
    for (const auto& agg : agg_exprs_) {
        const size_t idx = FindColIndex(input_cols_, agg.input_col);
        agg_input_indices_.push_back(idx);
        output_cols_.push_back(agg.output_col);
        output_types_.push_back(AggOutputType(agg.func, input_types_[idx]));
    }
    hash_slots_.assign(256, std::numeric_limits<size_t>::max());
}

void HashAggregateSink::Rehash(size_t new_cap) {
    hash_slots_.assign(new_cap, std::numeric_limits<size_t>::max());
    const size_t mask = new_cap - 1;
    for (size_t g = 0; g < groups_.size(); ++g) {
        size_t slot = groups_[g].hash & mask;
        while (hash_slots_[slot] != std::numeric_limits<size_t>::max()) {
            slot = (slot + 1) & mask;
        }
        hash_slots_[slot] = g;
    }
}

size_t HashAggregateSink::FindOrInsertGroup(uint64_t hash,
                                            const std::vector<vector::ScalarValue>& keys) {
    if ((groups_.size() + 1) * 2 >= hash_slots_.size()) {
        Rehash(hash_slots_.size() * 2);
    }
    const size_t mask = hash_slots_.size() - 1;
    size_t slot = hash & mask;
    while (true) {
        const size_t existing = hash_slots_[slot];
        if (existing == std::numeric_limits<size_t>::max()) {
            const size_t new_idx = groups_.size();
            GroupEntry entry;
            entry.hash = hash;
            entry.keys.reserve(keys.size());
            for (const auto& k : keys) {
                entry.keys.push_back(PersistScalarString(k, string_arena_.get()));
            }
            entry.aggs.resize(agg_exprs_.size());
            groups_.push_back(std::move(entry));
            hash_slots_[slot] = new_idx;
            return new_idx;
        }
        if (groups_[existing].hash == hash) {
            bool match = true;
            for (size_t k = 0; k < keys.size(); ++k) {
                if (!ScalarValuesEqual(groups_[existing].keys[k], keys[k])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return existing;
            }
        }
        slot = (slot + 1) & mask;
    }
}

void HashAggregateSink::Consume(vector::DataChunk& input) {
    if (input.Empty()) {
        return;
    }
    input.Flatten();
    const size_t n = input.Size();

    std::vector<vector::ScalarValue> keys(group_col_indices_.size());
    for (size_t r = 0; r < n; ++r) {
        uint64_t h = 0;
        for (size_t k = 0; k < group_col_indices_.size(); ++k) {
            keys[k] = input.Column(group_col_indices_[k]).GetValue(r);
            uint64_t kh = HashScalarValue(keys[k]);
            h ^= kh + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        }
        const size_t gidx = FindOrInsertGroup(h, keys);
        auto& aggs = groups_[gidx].aggs;
        for (size_t a = 0; a < agg_exprs_.size(); ++a) {
            const size_t col_idx = agg_input_indices_[a];
            UpdateAggState(aggs[a], agg_exprs_[a].func, input_types_[col_idx],
                           input.Column(col_idx).GetValue(r));
        }
    }
}

std::unique_ptr<SinkOperator> HashAggregateSink::CreateLocalSink() const {
    return std::make_unique<HashAggregateSink>(input_cols_, input_types_, group_by_cols_,
                                               agg_exprs_);
}

void HashAggregateSink::MergeLocalSink(SinkOperator& local) {
    auto& other = static_cast<HashAggregateSink&>(local);
    for (const auto& og : other.groups_) {
        const size_t gidx = FindOrInsertGroup(og.hash, og.keys);
        auto& dst_aggs = groups_[gidx].aggs;
        for (size_t a = 0; a < agg_exprs_.size(); ++a) {
            const auto& src = og.aggs[a];
            auto& dst = dst_aggs[a];
            if (src.count == 0) continue;
            dst.count += src.count;
            if (!src.has_val) continue;
            if (!dst.has_val) {
                dst.has_val = true;
                dst.sum_i64 = src.sum_i64;
                dst.sum_f64 = src.sum_f64;
                dst.min_i64 = src.min_i64;
                dst.max_i64 = src.max_i64;
                dst.min_f64 = src.min_f64;
                dst.max_f64 = src.max_f64;
            } else {
                dst.sum_i64 += src.sum_i64;
                dst.sum_f64 += src.sum_f64;
                dst.min_i64 = std::min(dst.min_i64, src.min_i64);
                dst.max_i64 = std::max(dst.max_i64, src.max_i64);
                dst.min_f64 = std::min(dst.min_f64, src.min_f64);
                dst.max_f64 = std::max(dst.max_f64, src.max_f64);
            }
        }
    }
}

void HashAggregateSink::Finalize() {
    // Global aggregate with 0 input rows still emits 1 row (COUNT=0, SUM/MIN/MAX/AVG=NULL).
    if (group_col_indices_.empty() && groups_.empty()) {
        GroupEntry empty_global;
        empty_global.aggs.resize(agg_exprs_.size());
        groups_.push_back(std::move(empty_global));
    }
}

std::unique_ptr<SourceOperator> HashAggregateSink::CreateSource() {
    std::vector<std::vector<vector::ScalarValue>> rows;
    rows.reserve(groups_.size());
    for (const auto& g : groups_) {
        std::vector<vector::ScalarValue> row;
        row.reserve(output_cols_.size());
        for (const auto& k : g.keys) {
            row.push_back(k);
        }
        for (size_t a = 0; a < agg_exprs_.size(); ++a) {
            row.push_back(FinalizeAggState(g.aggs[a], agg_exprs_[a].func,
                                           input_types_[agg_input_indices_[a]]));
        }
        rows.push_back(std::move(row));
    }
    return std::make_unique<MaterializedRowsSource>(
        output_cols_, output_types_, std::move(rows), string_arena_);
}

// ============================================================================
// StreamAggregateSink
// ============================================================================

StreamAggregateSink::StreamAggregateSink(std::vector<opt::ColumnId> input_cols,
                                         std::vector<vector::DataType> input_types,
                                         std::vector<opt::ColumnId> group_by_cols,
                                         std::vector<opt::AggExpr> agg_exprs)
    : input_types_(std::move(input_types)),
      agg_exprs_(std::move(agg_exprs)),
      string_arena_(std::make_shared<std::pmr::monotonic_buffer_resource>(64 * 1024)) {
    for (opt::ColumnId g : group_by_cols) {
        const size_t idx = FindColIndex(input_cols, g);
        group_col_indices_.push_back(idx);
        output_cols_.push_back(g);
        output_types_.push_back(input_types_[idx]);
    }
    for (const auto& agg : agg_exprs_) {
        const size_t idx = FindColIndex(input_cols, agg.input_col);
        agg_input_indices_.push_back(idx);
        output_cols_.push_back(agg.output_col);
        output_types_.push_back(AggOutputType(agg.func, input_types_[idx]));
    }
}

void StreamAggregateSink::FlushCurrentGroup() {
    if (has_current_) {
        completed_.push_back(std::move(current_));
        has_current_ = false;
    }
}

void StreamAggregateSink::Consume(vector::DataChunk& input) {
    if (input.Empty()) {
        return;
    }
    input.Flatten();
    const size_t n = input.Size();
    std::vector<vector::ScalarValue> keys(group_col_indices_.size());

    for (size_t r = 0; r < n; ++r) {
        for (size_t k = 0; k < group_col_indices_.size(); ++k) {
            keys[k] = input.Column(group_col_indices_[k]).GetValue(r);
        }
        bool same = has_current_;
        if (same) {
            for (size_t k = 0; k < keys.size(); ++k) {
                if (!ScalarValuesEqual(current_.keys[k], keys[k])) {
                    same = false;
                    break;
                }
            }
        }
        if (!same) {
            FlushCurrentGroup();
            current_.keys.clear();
            for (const auto& k : keys) {
                current_.keys.push_back(PersistScalarString(k, string_arena_.get()));
            }
            current_.aggs.assign(agg_exprs_.size(), AggState{});
            has_current_ = true;
        }
        for (size_t a = 0; a < agg_exprs_.size(); ++a) {
            const size_t col_idx = agg_input_indices_[a];
            UpdateAggState(current_.aggs[a], agg_exprs_[a].func, input_types_[col_idx],
                           input.Column(col_idx).GetValue(r));
        }
    }
}

void StreamAggregateSink::Finalize() {
    FlushCurrentGroup();
    if (group_col_indices_.empty() && completed_.empty()) {
        GroupRow empty_global;
        empty_global.aggs.resize(agg_exprs_.size());
        completed_.push_back(std::move(empty_global));
    }
}

std::unique_ptr<SourceOperator> StreamAggregateSink::CreateSource() {
    std::vector<std::vector<vector::ScalarValue>> rows;
    rows.reserve(completed_.size());
    for (const auto& g : completed_) {
        std::vector<vector::ScalarValue> row;
        row.reserve(output_cols_.size());
        for (const auto& k : g.keys) {
            row.push_back(k);
        }
        for (size_t a = 0; a < agg_exprs_.size(); ++a) {
            row.push_back(FinalizeAggState(g.aggs[a], agg_exprs_[a].func,
                                           input_types_[agg_input_indices_[a]]));
        }
        rows.push_back(std::move(row));
    }
    return std::make_unique<MaterializedRowsSource>(
        output_cols_, output_types_, std::move(rows), string_arena_);
}

// ============================================================================
// SortSink
// ============================================================================

SortSink::SortSink(std::vector<opt::ColumnId> input_cols, std::vector<vector::DataType> input_types,
                   std::vector<opt::SortKey> sort_keys)
    : output_cols_(std::move(input_cols)),
      output_types_(std::move(input_types)),
      sort_keys_(std::move(sort_keys)),
      string_arena_(std::make_shared<std::pmr::monotonic_buffer_resource>(64 * 1024)) {
    for (const auto& sk : sort_keys_) {
        sort_col_indices_.push_back(FindColIndex(output_cols_, sk.column_id));
        sort_ascending_.push_back(sk.ascending);
    }
}

bool SortSink::CompareRows(const std::vector<vector::ScalarValue>& a,
                           const std::vector<vector::ScalarValue>& b) const noexcept {
    for (size_t k = 0; k < sort_col_indices_.size(); ++k) {
        const size_t idx = sort_col_indices_[k];
        const int cmp = CompareScalarValues(a[idx], b[idx]);
        if (cmp != 0) {
            return sort_ascending_[k] ? (cmp < 0) : (cmp > 0);
        }
    }
    return false;
}

std::unique_ptr<SinkOperator> SortSink::CreateLocalSink() const {
    return std::make_unique<SortSink>(output_cols_, output_types_, sort_keys_);
}

void SortSink::MergeLocalSink(SinkOperator& local) {
    auto& other = static_cast<SortSink&>(local);
    if (other.rows_.empty()) return;
    extra_arenas_.push_back(other.string_arena_);
    const size_t mid = rows_.size();
    rows_.insert(rows_.end(), std::make_move_iterator(other.rows_.begin()),
                 std::make_move_iterator(other.rows_.end()));
    other.rows_.clear();
    if (mid > 0) {
        std::inplace_merge(rows_.begin(), rows_.begin() + static_cast<std::ptrdiff_t>(mid),
                           rows_.end(),
                           [this](const auto& a, const auto& b) { return CompareRows(a, b); });
    }
}

void SortSink::Consume(vector::DataChunk& input) {
    if (input.Empty()) {
        return;
    }
    input.Flatten();
    const size_t n = input.Size();
    const size_t ncols = input.ColumnCount();
    rows_.reserve(rows_.size() + n);
    for (size_t r = 0; r < n; ++r) {
        std::vector<vector::ScalarValue> row;
        row.reserve(ncols);
        for (size_t c = 0; c < ncols; ++c) {
            row.push_back(PersistScalarString(input.Column(c).GetValue(r), string_arena_.get()));
        }
        rows_.push_back(std::move(row));
    }
}

void SortSink::Finalize() {
    if (!std::is_sorted(rows_.begin(), rows_.end(),
                        [this](const auto& a, const auto& b) { return CompareRows(a, b); })) {
        std::stable_sort(rows_.begin(), rows_.end(),
                         [this](const auto& a, const auto& b) { return CompareRows(a, b); });
    }
}

std::unique_ptr<SourceOperator> SortSink::CreateSource() {
    return std::make_unique<MaterializedRowsSource>(
        output_cols_, output_types_, std::move(rows_), string_arena_, std::move(extra_arenas_));
}

}  // namespace vec::exec
