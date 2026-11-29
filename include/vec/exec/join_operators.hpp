#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <vector>

#include "opt/common/types.hpp"
#include "opt/ir/operators.hpp"
#include "opt/ir/scalar_expr.hpp"
#include "vec/exec/pipeline.hpp"
#include "vec/expr/expr_evaluator.hpp"
#include "vec/storage/btree.hpp"
#include "vec/storage/table.hpp"

namespace vec::exec {

/// Adapts a SourceOperator + PushOperators into a single pull-based SourceOperator.
class PipelineSourceAdapter final : public SourceOperator {
public:
    PipelineSourceAdapter(std::unique_ptr<SourceOperator> source,
                          std::vector<std::unique_ptr<PushOperator>> operators);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return output_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return output_types_;
    }
    bool NextChunk(vector::DataChunk& out) override;
    bool SupportsParallel() const noexcept override;
    std::unique_ptr<SourceOperator> CreateWorkerSource() override;

private:
    std::unique_ptr<SourceOperator> source_;
    std::vector<std::unique_ptr<PushOperator>> operators_;
    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;
    vector::DataChunk src_chunk_;
    std::vector<vector::DataChunk> stage_chunks_;
};

/// B+-Tree IndexScan with pushed_predicate evaluation and late materialization.
class IndexScanSource final : public SourceOperator {
public:
    IndexScanSource(std::shared_ptr<storage::Table> table,
                    std::shared_ptr<storage::BPlusTree> btree, size_t index_table_col_idx,
                    std::vector<size_t> col_indices, std::vector<opt::ColumnId> output_cols,
                    opt::ScalarExprPtr pushed_predicate = nullptr);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return output_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return output_types_;
    }
    bool NextChunk(vector::DataChunk& out) override;

private:
    std::shared_ptr<storage::Table> table_;
    std::vector<size_t> col_indices_;
    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;
    std::vector<storage::RowId> matched_row_ids_;
    size_t cursor_{0};
    std::unique_ptr<expr::ExprEvaluator> residual_filter_;
    vector::SelectionVector filter_sel_;
    vector::DataChunk scratch_chunk_;
};

/// Generic materializing sink buffering all rows for HashJoin build / NestedLoopJoin / SortMerge.
class MaterializeSink final : public SinkOperator {
public:
    MaterializeSink(std::vector<opt::ColumnId> cols, std::vector<vector::DataType> types);

    void Consume(vector::DataChunk& input) override;
    void Finalize() override {}

    const std::vector<opt::ColumnId>& Columns() const noexcept { return cols_; }
    const std::vector<vector::DataType>& Types() const noexcept { return types_; }
    const std::vector<std::vector<vector::ScalarValue>>& Rows() const noexcept { return rows_; }

private:
    std::vector<opt::ColumnId> cols_;
    std::vector<vector::DataType> types_;
    std::vector<std::vector<vector::ScalarValue>> rows_;
    std::shared_ptr<std::pmr::monotonic_buffer_resource> string_arena_;
};

/// Build-side sink for HashJoin using a power-of-two flat hash table with Fibonacci hashing.
class HashJoinBuildSink final : public SinkOperator {
public:
    HashJoinBuildSink(std::vector<opt::ColumnId> build_cols,
                      std::vector<vector::DataType> build_types,
                      std::vector<size_t> build_key_indices);

    void Consume(vector::DataChunk& input) override;
    void Finalize() override;

    bool SupportsParallel() const noexcept override { return true; }
    std::unique_ptr<SinkOperator> CreateLocalSink() const override;
    void MergeLocalSink(SinkOperator& local) override;

    const std::vector<opt::ColumnId>& Columns() const noexcept { return cols_; }
    const std::vector<vector::DataType>& Types() const noexcept { return types_; }
    const std::vector<std::vector<vector::ScalarValue>>& Rows() const noexcept { return rows_; }

    /// Probes the hash table for a single row's key(s), invoking `on_match(build_row_idx)`.
    size_t ProbeRow(const std::vector<vector::ScalarValue>& probe_keys,
                    std::vector<size_t>& out_matches) const;

    /// Computes hash and NULL-key flag directly from a flattened DataChunk row.
    static uint64_t ComputeChunkRowHash(const vector::DataChunk& chunk, size_t row,
                                        const std::vector<size_t>& key_cols,
                                        bool& out_has_null);

    /// Issues a software prefetch for the hash bucket corresponding to `hash`.
    void PrefetchSlot(uint64_t hash) const noexcept {
        if (!head_.empty()) {
#if defined(__GNUC__) || defined(__clang__)
            __builtin_prefetch(&head_[HashSlot(hash)], 0, 1);
#else
            (void)hash;
#endif
        }
    }

    /// Probes the hash table using a precomputed hash without allocating a key vector.
    size_t ProbeChunkRowWithHash(const vector::DataChunk& chunk, size_t row,
                                 const std::vector<size_t>& key_cols, uint64_t hash,
                                 std::vector<size_t>& out_matches) const;

private:
    static constexpr uint64_t kFibMul = 11400714819323198485ULL;

    size_t HashSlot(uint64_t h) const noexcept { return (h * kFibMul) >> shift_; }

    std::vector<opt::ColumnId> cols_;
    std::vector<vector::DataType> types_;
    std::vector<size_t> key_indices_;

    std::vector<std::vector<vector::ScalarValue>> rows_;
    std::vector<uint64_t> row_hashes_;
    std::vector<size_t> head_;  // power-of-two buckets -> first row idx (SIZE_MAX = empty)
    std::vector<size_t> next_;  // intrusive linked list per build row
    unsigned shift_{56};
    std::shared_ptr<std::pmr::monotonic_buffer_resource> string_arena_;
    std::vector<std::shared_ptr<std::pmr::monotonic_buffer_resource>> extra_arenas_;
};

/// Probe-side SourceOperator for HashJoin (INNER / LEFT) supporting equi-keys + residual filter.
class HashJoinSource final : public SourceOperator {
public:
    HashJoinSource(std::unique_ptr<SourceOperator> probe_source,
                   std::shared_ptr<HashJoinBuildSink> build_sink, opt::JoinType join_type,
                   std::vector<size_t> probe_key_indices,
                   opt::ScalarExprPtr residual_condition = nullptr);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return output_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return output_types_;
    }
    bool NextChunk(vector::DataChunk& out) override;
    bool SupportsParallel() const noexcept override { return probe_source_->SupportsParallel(); }
    std::unique_ptr<SourceOperator> CreateWorkerSource() override;

private:
    std::unique_ptr<SourceOperator> probe_source_;
    std::shared_ptr<HashJoinBuildSink> build_sink_;
    opt::JoinType join_type_;
    std::vector<size_t> probe_key_indices_;
    opt::ScalarExprPtr residual_condition_;

    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;

    vector::DataChunk probe_chunk_;
    std::vector<uint64_t> probe_hashes_;
    std::vector<uint8_t> probe_has_null_;
    size_t probe_row_{0};
    std::vector<size_t> current_matches_;
    size_t match_cursor_{0};

    std::unique_ptr<expr::ExprEvaluator> residual_eval_;
    vector::DataChunk eval_chunk_;
    vector::SelectionVector eval_sel_;
};

/// SortMergeJoin SourceOperator (INNER / LEFT) assuming both inputs are sorted on keys.
class SortMergeJoinSource final : public SourceOperator {
public:
    SortMergeJoinSource(std::unique_ptr<SourceOperator> left_source,
                        std::shared_ptr<MaterializeSink> right_sink, opt::JoinType join_type,
                        std::vector<size_t> left_key_indices,
                        std::vector<size_t> right_key_indices,
                        opt::ScalarExprPtr residual_condition = nullptr);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return output_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return output_types_;
    }
    bool NextChunk(vector::DataChunk& out) override;

private:
    std::unique_ptr<SourceOperator> left_source_;
    std::shared_ptr<MaterializeSink> right_sink_;
    opt::JoinType join_type_;
    std::vector<size_t> left_key_indices_;
    std::vector<size_t> right_key_indices_;

    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;

    vector::DataChunk left_chunk_;
    size_t left_row_{0};
    size_t right_cursor_{0};
    size_t right_match_idx_{0};
    bool in_run_{false};
    size_t run_start_{0};
    size_t run_end_{0};
    bool left_matched_any_{false};

    std::unique_ptr<expr::ExprEvaluator> residual_eval_;
    vector::DataChunk eval_chunk_;
    vector::SelectionVector eval_sel_;
};

/// NestedLoopJoin SourceOperator (INNER / LEFT) supporting arbitrary ScalarExpr predicates.
class NestedLoopJoinSource final : public SourceOperator {
public:
    NestedLoopJoinSource(std::unique_ptr<SourceOperator> left_source,
                         std::shared_ptr<MaterializeSink> right_sink, opt::JoinType join_type,
                         opt::ScalarExprPtr condition);

    const std::vector<opt::ColumnId>& OutputColumns() const noexcept override {
        return output_cols_;
    }
    const std::vector<vector::DataType>& OutputTypes() const noexcept override {
        return output_types_;
    }
    bool NextChunk(vector::DataChunk& out) override;

private:
    std::unique_ptr<SourceOperator> left_source_;
    std::shared_ptr<MaterializeSink> right_sink_;
    opt::JoinType join_type_;

    std::vector<opt::ColumnId> output_cols_;
    std::vector<vector::DataType> output_types_;

    vector::DataChunk left_chunk_;
    size_t left_row_{0};
    size_t right_row_{0};
    bool left_matched_{false};

    std::unique_ptr<expr::ExprEvaluator> cond_eval_;
    vector::DataChunk eval_chunk_;
    vector::SelectionVector eval_sel_;
};

}  // namespace vec::exec
