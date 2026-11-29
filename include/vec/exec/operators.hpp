#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "opt/catalog/catalog.hpp"
#include "opt/common/types.hpp"
#include "opt/ir/operators.hpp"
#include "opt/ir/scalar_expr.hpp"
#include "vec/exec/pipeline.hpp"
#include "vec/expr/expr_evaluator.hpp"
#include "vec/storage/table.hpp"

namespace vec::exec {

/// Simple range predicate extracted for RowGroup ZoneMap pruning during SeqScan.
struct ZoneMapPredicate {
    size_t table_col_idx{0};
    opt::CompOp op{opt::CompOp::kEq};
    vector::ScalarValue literal;
};

/// Morsel/row-group sequential scan with projection pushdown and ZoneMap pruning.
class SeqScanSource final : public SourceOperator {
public:
    static constexpr size_t kMorselRows = 16384;

    struct MorselState {
        std::atomic<size_t> next_morsel{0};
        std::atomic<size_t> row_groups_skipped{0};
    };

    SeqScanSource(std::shared_ptr<storage::Table> table, std::vector<size_t> col_indices,
                  std::vector<opt::ColumnId> output_cols,
                  std::vector<ZoneMapPredicate> zone_predicates = {},
                  std::shared_ptr<MorselState> shared_state = nullptr);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return output_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return output_types_;
    }
    bool NextChunk(vector::DataChunk& out) override;

    bool SupportsParallel() const noexcept override { return true; }
    std::unique_ptr<SourceOperator> CreateWorkerSource() override;

    size_t RowGroupsSkipped() const noexcept {
        return morsel_state_->row_groups_skipped.load(std::memory_order_relaxed);
    }

    /// Enables late materialization: reads only predicate columns first, evaluates `predicate`,
    /// and materializes remaining payload columns only for matching rows.
    /// Returns true if enabled (at least 1 payload column exists outside the predicate).
    bool SetLateMaterializationFilter(opt::ScalarExprPtr predicate,
                                      std::shared_ptr<OperatorMetrics> filter_metrics = nullptr);

private:
    bool CanPruneRowGroup(const storage::RowGroup& rg) const noexcept;
    bool AdvanceMorsel();

    std::shared_ptr<storage::Table> table_;
    std::vector<size_t> col_indices_;
    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;
    std::vector<ZoneMapPredicate> zone_predicates_;
    std::shared_ptr<MorselState> morsel_state_;

    // Optional late-materialization filter state
    opt::ScalarExprPtr late_pred_;
    std::shared_ptr<OperatorMetrics> filter_metrics_;
    std::vector<size_t> pred_positions_;
    std::vector<size_t> pred_col_indices_;
    std::vector<size_t> payload_positions_;
    std::unique_ptr<expr::ExprEvaluator> late_eval_;
    vector::DataChunk pred_chunk_;
    vector::SelectionVector late_sel_;

    size_t morsels_per_rg_{1};
    size_t total_morsels_{0};
    size_t cur_rg_{0};
    size_t cur_row_{0};
    size_t cur_morsel_end_{0};
};

/// Zero-copy SIMD Filter operator producing/intersecting a SelectionVector.
class FilterOperator final : public PushOperator {
public:
    FilterOperator(const opt::ScalarExprPtr& predicate, std::vector<opt::ColumnId> schema_cols,
                   std::vector<vector::DataType> schema_types);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return schema_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return schema_types_;
    }
    void Execute(vector::DataChunk& input, vector::DataChunk& output) override;
    std::unique_ptr<PushOperator> Clone() const override;

private:
    opt::ScalarExprPtr predicate_;
    std::vector<opt::ColumnId> schema_cols_;
    std::vector<vector::DataType> schema_types_;
    expr::ExprEvaluator evaluator_;
    vector::SelectionVector sel_;
};

/// Custom filter operator for post-optimizer predicates (e.g., LIKE, IN-subquery hash set).
class CustomFilterOperator final : public PushOperator {
public:
    using FilterFn = std::function<size_t(
        const std::vector<opt::ColumnId>&, const std::vector<vector::DataType>&,
        const vector::DataChunk&, vector::SelectionVector&)>;

    CustomFilterOperator(FilterFn fn, std::vector<opt::ColumnId> schema_cols,
                         std::vector<vector::DataType> schema_types);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return schema_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return schema_types_;
    }
    void Execute(vector::DataChunk& input, vector::DataChunk& output) override;
    std::unique_ptr<PushOperator> Clone() const override;

private:
    FilterFn fn_;
    std::vector<opt::ColumnId> schema_cols_;
    std::vector<vector::DataType> schema_types_;
    vector::SelectionVector sel_;
};

/// Projection operator supporting column pass-through, computed ScalarExprs, and custom evaluators.
class ProjectOperator final : public PushOperator {
public:
    using CustomEvalFn = std::function<void(const vector::DataChunk&, vector::ColumnVector&)>;

    struct ExprOrCustom {
        opt::ScalarExprPtr expr;
        CustomEvalFn custom_fn;
        vector::DataType custom_type{vector::DataType::kFloat64};
    };

    /// Column-ID pass-through projection (used for opt::Project).
    ProjectOperator(std::vector<opt::ColumnId> input_cols,
                    std::vector<vector::DataType> input_types,
                    std::vector<opt::ColumnId> projected_cols);

    /// Expression-list projection (for computed projections).
    ProjectOperator(std::vector<opt::ColumnId> input_cols,
                    std::vector<vector::DataType> input_types,
                    std::vector<opt::ScalarExprPtr> exprs,
                    std::vector<opt::ColumnId> output_cols);

    /// Mixed ScalarExpr / custom callback projection.
    ProjectOperator(std::vector<opt::ColumnId> input_cols,
                    std::vector<vector::DataType> input_types,
                    std::vector<ExprOrCustom> items,
                    std::vector<opt::ColumnId> output_cols);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return output_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return output_types_;
    }
    void Execute(vector::DataChunk& input, vector::DataChunk& output) override;
    std::unique_ptr<PushOperator> Clone() const override;

private:
    std::vector<opt::ColumnId> input_cols_;
    std::vector<vector::DataType> input_types_;
    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;
    std::vector<size_t> passthrough_indices_;
    std::vector<ExprOrCustom> items_;
    std::vector<std::optional<expr::ExprEvaluator>> expr_evaluators_;
    std::vector<CustomEvalFn> custom_fns_;
    bool is_expr_mode_{false};
};

/// Blocking HashAggregate sink supporting COUNT, SUM, MIN, MAX, AVG over 0+ group keys.
class HashAggregateSink final : public SinkOperator,
                                public std::enable_shared_from_this<HashAggregateSink> {
public:
    HashAggregateSink(std::vector<opt::ColumnId> input_cols,
                      std::vector<vector::DataType> input_types,
                      std::vector<opt::ColumnId> group_by_cols,
                      std::vector<opt::AggExpr> agg_exprs);

    void Consume(vector::DataChunk& input) override;
    void Finalize() override;
    std::unique_ptr<SourceOperator> CreateSource() override;

    bool SupportsParallel() const noexcept override { return true; }
    std::unique_ptr<SinkOperator> CreateLocalSink() const override;
    void MergeLocalSink(SinkOperator& local) override;

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept { return output_cols_; }
    const std::vector<vector::DataType>& OutputTypes() const noexcept { return output_types_; }

private:
    friend class HashAggregateSource;

    struct AggState {
        int64_t count{0};
        int64_t sum_i64{0};
        double sum_f64{0.0};
        int64_t min_i64{0};
        int64_t max_i64{0};
        double min_f64{0.0};
        double max_f64{0.0};
        bool has_val{false};
    };

    struct GroupEntry {
        uint64_t hash{0};
        std::vector<vector::ScalarValue> keys;
        std::vector<AggState> aggs;
    };

    size_t FindOrInsertGroup(uint64_t hash, const std::vector<vector::ScalarValue>& keys);
    void Rehash(size_t new_cap);

    std::vector<opt::ColumnId> input_cols_;
    std::vector<vector::DataType> input_types_;
    std::vector<opt::ColumnId> group_by_cols_;
    std::vector<size_t> group_col_indices_;
    std::vector<opt::AggExpr> agg_exprs_;
    std::vector<size_t> agg_input_indices_;

    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;

    std::vector<GroupEntry> groups_;
    std::vector<size_t> hash_slots_;  // SIZE_MAX = empty
    std::shared_ptr<std::pmr::monotonic_buffer_resource> string_arena_;
};

/// Streaming Aggregate sink (assumes input is sorted on group_by_cols).
class StreamAggregateSink final : public SinkOperator {
public:
    StreamAggregateSink(std::vector<opt::ColumnId> input_cols,
                        std::vector<vector::DataType> input_types,
                        std::vector<opt::ColumnId> group_by_cols,
                        std::vector<opt::AggExpr> agg_exprs);

    void Consume(vector::DataChunk& input) override;
    void Finalize() override;
    std::unique_ptr<SourceOperator> CreateSource() override;

private:
    // Delegates to HashAggregateSink-compatible state per contiguous group run.
    struct AggState {
        int64_t count{0};
        int64_t sum_i64{0};
        double sum_f64{0.0};
        int64_t min_i64{0};
        int64_t max_i64{0};
        double min_f64{0.0};
        double max_f64{0.0};
        bool has_val{false};
    };

    struct GroupRow {
        std::vector<vector::ScalarValue> keys;
        std::vector<AggState> aggs;
    };

    void FlushCurrentGroup();

    std::vector<size_t> group_col_indices_;
    std::vector<vector::DataType> input_types_;
    std::vector<opt::AggExpr> agg_exprs_;
    std::vector<size_t> agg_input_indices_;

    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;

    bool has_current_{false};
    GroupRow current_;
    std::vector<GroupRow> completed_;
    std::shared_ptr<std::pmr::monotonic_buffer_resource> string_arena_;
};

/// Blocking Sort sink buffering chunks and sorting by `sort_keys`.
class SortSink final : public SinkOperator {
public:
    SortSink(std::vector<opt::ColumnId> input_cols, std::vector<vector::DataType> input_types,
             std::vector<opt::SortKey> sort_keys);

    void Consume(vector::DataChunk& input) override;
    void Finalize() override;
    std::unique_ptr<SourceOperator> CreateSource() override;

    bool SupportsParallel() const noexcept override { return true; }
    std::unique_ptr<SinkOperator> CreateLocalSink() const override;
    void MergeLocalSink(SinkOperator& local) override;

private:
    bool CompareRows(const std::vector<vector::ScalarValue>& a,
                     const std::vector<vector::ScalarValue>& b) const noexcept;

    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;
    std::vector<opt::SortKey> sort_keys_;
    std::vector<size_t> sort_col_indices_;
    std::vector<bool> sort_ascending_;

    // Materialized rows for sorting
    std::vector<std::vector<vector::ScalarValue>> rows_;
    std::shared_ptr<std::pmr::monotonic_buffer_resource> string_arena_;
    std::vector<std::shared_ptr<std::pmr::monotonic_buffer_resource>> extra_arenas_;
};

}  // namespace vec::exec
