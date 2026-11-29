#pragma once

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <unordered_map>
#include <vector>

#include "opt/common/types.hpp"
#include "opt/ir/scalar_expr.hpp"
#include "vec/vector/column_vector.hpp"
#include "vec/vector/data_chunk.hpp"
#include "vec/vector/selection_vector.hpp"
#include "vec/vector/types.hpp"

namespace vec::expr {

/// Flat, cache-friendly compiled representation of an `opt::ScalarExpr` tree.
class CompiledExpr {
public:
    enum class OpKind : uint8_t {
        kColumnRef,
        kLiteral,
        kComparison,
        kBoolOp,
        kArith,
        kIsNull,
    };

    struct Node {
        OpKind kind;
        vector::DataType result_type{vector::DataType::kInt64};
        size_t input_col_idx{0};
        vector::ScalarValue literal_val;
        opt::CompOp comp_op{opt::CompOp::kEq};
        opt::BoolOp bool_op{opt::BoolOp::kAnd};
        opt::ArithOp arith_op{opt::ArithOp::kAdd};
        bool is_not_null{false};
        int left_node{-1};
        int right_node{-1};
    };

    CompiledExpr() = default;

    /// Compiles `expr` against `col_map` (mapping `opt::ColumnId` -> chunk column index)
    /// and `col_types` (physical types of each chunk column).
    static CompiledExpr Compile(const opt::ScalarExprPtr& expr,
                                const std::unordered_map<opt::ColumnId, size_t>& col_map,
                                const std::vector<vector::DataType>& col_types);

    /// Convenience overload taking an ordered list of `opt::ColumnId`s matching chunk columns.
    static CompiledExpr Compile(const opt::ScalarExprPtr& expr,
                                const std::vector<opt::ColumnId>& schema_cols,
                                const std::vector<vector::DataType>& col_types);

    vector::DataType ResultType() const noexcept;
    const std::vector<Node>& Nodes() const noexcept { return nodes_; }
    bool Empty() const noexcept { return nodes_.empty(); }

private:
    int CompileNode(const opt::ScalarExprPtr& expr,
                    const std::unordered_map<opt::ColumnId, size_t>& col_map,
                    const std::vector<vector::DataType>& col_types);

    std::vector<Node> nodes_;
};

/// Evaluates a CompiledExpr over `DataChunk`s using SIMD kernels and reusable scratch vectors.
class ExprEvaluator {
public:
    explicit ExprEvaluator(CompiledExpr expr,
                           std::pmr::memory_resource* mr = std::pmr::get_default_resource());

    /// Evaluates the expression on `input` (for `Project` / general expressions), writing
    /// the result into `out` for `input.RawSize()` rows (or `input.Size()` if flat).
    void Evaluate(const vector::DataChunk& input, vector::ColumnVector& out);

    /// Evaluates a boolean predicate on `input` (for `Filter`), writing matching row indices
    /// (in `[0, input.RawSize())` if `!input.HasSelection()`, or subset of `input.Selection()`)
    /// into `out_sel` and returning the number of matching rows.
    size_t EvaluateFilter(const vector::DataChunk& input, vector::SelectionVector& out_sel);

private:
    void EnsureScratch(size_t capacity);
    void EvalNode(size_t node_idx, const vector::DataChunk& input, size_t count);

    CompiledExpr expr_;
    std::pmr::memory_resource* mr_;
    std::vector<vector::ColumnVector> scratch_;
};

}  // namespace vec::expr
