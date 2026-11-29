#include "vec/expr/expr_evaluator.hpp"

#include <algorithm>
#include <cassert>
#include <stdexcept>

#include "vec/expr/simd_ops.hpp"

namespace vec::expr {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

vector::DataType PromoteNumeric(vector::DataType a, vector::DataType b) noexcept {
    if (a == vector::DataType::kFloat64 || b == vector::DataType::kFloat64) {
        return vector::DataType::kFloat64;
    }
    return vector::DataType::kInt64;
}

void CastInt64ToFloat64(const int64_t* src, double* dst, size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) {
        dst[i] = static_cast<double>(src[i]);
    }
}

void MaterializeBoolValidity(vector::ColumnVector& out, size_t count) noexcept {
    if (!out.Validity().IsAllValid()) {
        uint8_t* vals = out.MutableData<uint8_t>();
        for (size_t i = 0; i < count; ++i) {
            if (!out.Validity().IsValid(i)) {
                vals[i] = 0;
            }
        }
    }
}

}  // namespace

CompiledExpr CompiledExpr::Compile(const opt::ScalarExprPtr& expr,
                                   const std::unordered_map<opt::ColumnId, size_t>& col_map,
                                   const std::vector<vector::DataType>& col_types) {
    CompiledExpr ce;
    if (expr) {
        ce.CompileNode(expr, col_map, col_types);
    }
    return ce;
}

CompiledExpr CompiledExpr::Compile(const opt::ScalarExprPtr& expr,
                                   const std::vector<opt::ColumnId>& schema_cols,
                                   const std::vector<vector::DataType>& col_types) {
    std::unordered_map<opt::ColumnId, size_t> col_map;
    col_map.reserve(schema_cols.size());
    for (size_t i = 0; i < schema_cols.size(); ++i) {
        col_map.emplace(schema_cols[i], i);
    }
    return Compile(expr, col_map, col_types);
}

vector::DataType CompiledExpr::ResultType() const noexcept {
    assert(!nodes_.empty());
    return nodes_.back().result_type;
}

int CompiledExpr::CompileNode(const opt::ScalarExprPtr& expr,
                              const std::unordered_map<opt::ColumnId, size_t>& col_map,
                              const std::vector<vector::DataType>& col_types) {
    return std::visit(
        Overloaded{
            [&](const opt::ColumnRefExpr& e) -> int {
                auto it = col_map.find(e.column_id);
                if (it == col_map.end()) {
                    throw std::runtime_error("ColumnId not found in expression schema");
                }
                Node n;
                n.kind = OpKind::kColumnRef;
                n.input_col_idx = it->second;
                n.result_type = col_types.at(n.input_col_idx);
                nodes_.push_back(std::move(n));
                return static_cast<int>(nodes_.size() - 1);
            },
            [&](const opt::LiteralExpr& e) -> int {
                Node n;
                n.kind = OpKind::kLiteral;
                std::visit(
                    Overloaded{
                        [&](int64_t v) {
                            n.result_type = vector::DataType::kInt64;
                            n.literal_val = v;
                        },
                        [&](double v) {
                            n.result_type = vector::DataType::kFloat64;
                            n.literal_val = v;
                        },
                        [&](bool v) {
                            n.result_type = vector::DataType::kBool;
                            n.literal_val = v;
                        },
                        [&](const std::string& v) {
                            n.result_type = vector::DataType::kString;
                            n.literal_val = vector::StringView::FromExternal(v);
                        },
                    },
                    e.value);
                nodes_.push_back(std::move(n));
                return static_cast<int>(nodes_.size() - 1);
            },
            [&](const opt::ComparisonExpr& e) -> int {
                int l = CompileNode(e.left, col_map, col_types);
                int r = CompileNode(e.right, col_map, col_types);
                Node n;
                n.kind = OpKind::kComparison;
                n.result_type = vector::DataType::kBool;
                n.comp_op = e.op;
                n.left_node = l;
                n.right_node = r;
                nodes_.push_back(std::move(n));
                return static_cast<int>(nodes_.size() - 1);
            },
            [&](const opt::LogicalBoolExpr& e) -> int {
                int l = CompileNode(e.left, col_map, col_types);
                int r = CompileNode(e.right, col_map, col_types);
                Node n;
                n.kind = OpKind::kBoolOp;
                n.result_type = vector::DataType::kBool;
                n.bool_op = e.op;
                n.left_node = l;
                n.right_node = r;
                nodes_.push_back(std::move(n));
                return static_cast<int>(nodes_.size() - 1);
            },
            [&](const opt::BinaryArithExpr& e) -> int {
                int l = CompileNode(e.left, col_map, col_types);
                int r = CompileNode(e.right, col_map, col_types);
                Node n;
                n.kind = OpKind::kArith;
                n.result_type = PromoteNumeric(nodes_[l].result_type, nodes_[r].result_type);
                n.arith_op = e.op;
                n.left_node = l;
                n.right_node = r;
                nodes_.push_back(std::move(n));
                return static_cast<int>(nodes_.size() - 1);
            },
            [&](const opt::IsNullExpr& e) -> int {
                int c = CompileNode(e.child, col_map, col_types);
                Node n;
                n.kind = OpKind::kIsNull;
                n.result_type = vector::DataType::kBool;
                n.is_not_null = e.is_not_null;
                n.left_node = c;
                nodes_.push_back(std::move(n));
                return static_cast<int>(nodes_.size() - 1);
            },
        },
        expr->node);
}

ExprEvaluator::ExprEvaluator(CompiledExpr expr, std::pmr::memory_resource* mr)
    : expr_(std::move(expr)), mr_(mr ? mr : std::pmr::get_default_resource()) {}

void ExprEvaluator::EnsureScratch(size_t capacity) {
    const auto& nodes = expr_.Nodes();
    if (scratch_.size() == nodes.size() &&
        (scratch_.empty() || scratch_[0].Capacity() >= capacity)) {
        return;
    }
    scratch_.clear();
    scratch_.reserve(nodes.size());
    for (const auto& n : nodes) {
        scratch_.emplace_back(n.result_type, std::max(capacity, vector::kVectorSize), mr_);
    }
}

void ExprEvaluator::EvalNode(size_t node_idx, const vector::DataChunk& input, size_t count) {
    const auto& n = expr_.Nodes()[node_idx];
    auto& out = scratch_[node_idx];
    out.Reset();

    switch (n.kind) {
        case CompiledExpr::OpKind::kColumnRef: {
            const auto& src = input.Column(n.input_col_idx);
            src.CopyTo(out, nullptr, count);
            return;
        }
        case CompiledExpr::OpKind::kLiteral: {
            out.SetConstant(n.literal_val);
            return;
        }
        case CompiledExpr::OpKind::kIsNull: {
            EvalNode(static_cast<size_t>(n.left_node), input, count);
            const auto& child = scratch_[static_cast<size_t>(n.left_node)];
            uint8_t* dst = out.MutableData<uint8_t>();
            out.Validity().SetAllValid();
            for (size_t i = 0; i < count; ++i) {
                const bool valid = child.IsValid(i);
                dst[i] = (n.is_not_null ? valid : !valid) ? 1 : 0;
            }
            return;
        }
        case CompiledExpr::OpKind::kArith: {
            EvalNode(static_cast<size_t>(n.left_node), input, count);
            EvalNode(static_cast<size_t>(n.right_node), input, count);
            auto& lhs = scratch_[static_cast<size_t>(n.left_node)];
            auto& rhs = scratch_[static_cast<size_t>(n.right_node)];

            const bool lhs_const = (lhs.Encoding() == vector::VectorEncoding::kConstant);
            const bool rhs_const = (rhs.Encoding() == vector::VectorEncoding::kConstant);

            if (lhs_const && rhs_const) {
                lhs.Flatten(count);
                rhs.Flatten(count);
            } else if (lhs_const && !rhs_const) {
                lhs.Flatten(count);
            }

            // Null-mask propagation
            out.Validity().CopyFrom(lhs.Validity(), count);
            if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                if (!rhs.IsValid(0)) {
                    out.Validity().SetAllInvalid();
                }
            } else {
                out.Validity().AndWith(rhs.Validity(), count);
            }

            if (n.result_type == vector::DataType::kInt64) {
                if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                    ArithInt64Const(lhs.Data<int64_t>(), rhs.Data<int64_t>()[0],
                                    out.MutableData<int64_t>(), count, n.arith_op);
                } else {
                    ArithInt64(lhs.Data<int64_t>(), rhs.Data<int64_t>(),
                               out.MutableData<int64_t>(), count, n.arith_op);
                }
                if (n.arith_op == opt::ArithOp::kDiv) {
                    const int64_t* rptr = rhs.Data<int64_t>();
                    if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                        if (rptr[0] == 0) out.Validity().SetAllInvalid();
                    } else {
                        for (size_t i = 0; i < count; ++i) {
                            if (rptr[i] == 0) out.Validity().SetInvalid(i);
                        }
                    }
                }
            } else {
                // Float64 (promote INT64 operand if needed)
                vector::ColumnVector lhs_f(vector::DataType::kFloat64, out.Capacity(), mr_);
                vector::ColumnVector rhs_f(vector::DataType::kFloat64, out.Capacity(), mr_);
                const double* lptr = nullptr;
                const double* rptr = nullptr;

                if (lhs.Type() == vector::DataType::kInt64) {
                    CastInt64ToFloat64(lhs.Data<int64_t>(), lhs_f.MutableData<double>(), count);
                    lptr = lhs_f.Data<double>();
                } else {
                    lptr = lhs.Data<double>();
                }

                if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                    double rconst = (rhs.Type() == vector::DataType::kInt64)
                                        ? static_cast<double>(rhs.Data<int64_t>()[0])
                                        : rhs.Data<double>()[0];
                    ArithFloat64Const(lptr, rconst, out.MutableData<double>(), count, n.arith_op);
                } else {
                    if (rhs.Type() == vector::DataType::kInt64) {
                        CastInt64ToFloat64(rhs.Data<int64_t>(), rhs_f.MutableData<double>(), count);
                        rptr = rhs_f.Data<double>();
                    } else {
                        rptr = rhs.Data<double>();
                    }
                    ArithFloat64(lptr, rptr, out.MutableData<double>(), count, n.arith_op);
                }
            }
            return;
        }
        case CompiledExpr::OpKind::kComparison: {
            EvalNode(static_cast<size_t>(n.left_node), input, count);
            EvalNode(static_cast<size_t>(n.right_node), input, count);
            auto& lhs = scratch_[static_cast<size_t>(n.left_node)];
            auto& rhs = scratch_[static_cast<size_t>(n.right_node)];

            if (lhs.Encoding() == vector::VectorEncoding::kConstant) {
                lhs.Flatten(count);
            }

            out.Validity().CopyFrom(lhs.Validity(), count);
            if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                if (!rhs.IsValid(0)) {
                    out.Validity().SetAllInvalid();
                }
            } else {
                out.Validity().AndWith(rhs.Validity(), count);
            }

            uint8_t* dst = out.MutableData<uint8_t>();
            std::fill_n(dst, count, uint8_t{0});

            const auto cmp_type = (lhs.Type() == vector::DataType::kFloat64 ||
                                   rhs.Type() == vector::DataType::kFloat64)
                                      ? vector::DataType::kFloat64
                                      : lhs.Type();

            if (cmp_type == vector::DataType::kInt64) {
                vector::SelectionVector tmp_sel(out.Capacity(), mr_);
                size_t matched = 0;
                if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                    matched = FilterCompareInt64Const(lhs.Data<int64_t>(), rhs.Data<int64_t>()[0],
                                                      count, n.comp_op, tmp_sel.MutableData());
                } else {
                    matched = FilterCompareInt64(lhs.Data<int64_t>(), rhs.Data<int64_t>(), count,
                                                 n.comp_op, tmp_sel.MutableData());
                }
                for (size_t i = 0; i < matched; ++i) {
                    dst[tmp_sel.Data()[i]] = 1;
                }
            } else if (cmp_type == vector::DataType::kFloat64) {
                vector::ColumnVector lhs_f(vector::DataType::kFloat64, out.Capacity(), mr_);
                vector::ColumnVector rhs_f(vector::DataType::kFloat64, out.Capacity(), mr_);
                const double* lptr = (lhs.Type() == vector::DataType::kInt64)
                                         ? (CastInt64ToFloat64(lhs.Data<int64_t>(),
                                                               lhs_f.MutableData<double>(), count),
                                            lhs_f.Data<double>())
                                         : lhs.Data<double>();

                vector::SelectionVector tmp_sel(out.Capacity(), mr_);
                size_t matched = 0;
                if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                    const double rconst = (rhs.Type() == vector::DataType::kInt64)
                                              ? static_cast<double>(rhs.Data<int64_t>()[0])
                                              : rhs.Data<double>()[0];
                    matched = FilterCompareFloat64Const(lptr, rconst, count, n.comp_op,
                                                        tmp_sel.MutableData());
                } else {
                    const double* rptr =
                        (rhs.Type() == vector::DataType::kInt64)
                            ? (CastInt64ToFloat64(rhs.Data<int64_t>(), rhs_f.MutableData<double>(),
                                                  count),
                               rhs_f.Data<double>())
                            : rhs.Data<double>();
                    matched =
                        FilterCompareFloat64(lptr, rptr, count, n.comp_op, tmp_sel.MutableData());
                }
                for (size_t i = 0; i < matched; ++i) {
                    dst[tmp_sel.Data()[i]] = 1;
                }
            } else if (cmp_type == vector::DataType::kString) {
                if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                    const auto* lptr = lhs.Data<vector::StringView>();
                    const auto rconst = rhs.Data<vector::StringView>()[0];
                    for (size_t i = 0; i < count; ++i) {
                        bool res = false;
                        switch (n.comp_op) {
                            case opt::CompOp::kEq: res = (lptr[i] == rconst); break;
                            case opt::CompOp::kNe: res = (lptr[i] != rconst); break;
                            case opt::CompOp::kLt: res = (lptr[i] < rconst); break;
                            case opt::CompOp::kLe: res = (lptr[i] <= rconst); break;
                            case opt::CompOp::kGt: res = (lptr[i] > rconst); break;
                            case opt::CompOp::kGe: res = (lptr[i] >= rconst); break;
                        }
                        dst[i] = res ? 1 : 0;
                    }
                } else {
                    const auto* lptr = lhs.Data<vector::StringView>();
                    const auto* rptr = rhs.Data<vector::StringView>();
                    for (size_t i = 0; i < count; ++i) {
                        bool res = false;
                        switch (n.comp_op) {
                            case opt::CompOp::kEq: res = (lptr[i] == rptr[i]); break;
                            case opt::CompOp::kNe: res = (lptr[i] != rptr[i]); break;
                            case opt::CompOp::kLt: res = (lptr[i] < rptr[i]); break;
                            case opt::CompOp::kLe: res = (lptr[i] <= rptr[i]); break;
                            case opt::CompOp::kGt: res = (lptr[i] > rptr[i]); break;
                            case opt::CompOp::kGe: res = (lptr[i] >= rptr[i]); break;
                        }
                        dst[i] = res ? 1 : 0;
                    }
                }
            } else {
                // Bool comparison
                if (rhs.Encoding() == vector::VectorEncoding::kConstant) {
                    const uint8_t* lptr = lhs.Data<uint8_t>();
                    const uint8_t rconst = rhs.Data<uint8_t>()[0];
                    for (size_t i = 0; i < count; ++i) {
                        dst[i] = (n.comp_op == opt::CompOp::kEq) ? (lptr[i] == rconst)
                                                                 : (lptr[i] != rconst);
                    }
                } else {
                    const uint8_t* lptr = lhs.Data<uint8_t>();
                    const uint8_t* rptr = rhs.Data<uint8_t>();
                    for (size_t i = 0; i < count; ++i) {
                        dst[i] = (n.comp_op == opt::CompOp::kEq) ? (lptr[i] == rptr[i])
                                                                 : (lptr[i] != rptr[i]);
                    }
                }
            }
            MaterializeBoolValidity(out, count);
            return;
        }
        case CompiledExpr::OpKind::kBoolOp: {
            EvalNode(static_cast<size_t>(n.left_node), input, count);
            EvalNode(static_cast<size_t>(n.right_node), input, count);
            auto& lhs = scratch_[static_cast<size_t>(n.left_node)];
            auto& rhs = scratch_[static_cast<size_t>(n.right_node)];
            if (lhs.Encoding() == vector::VectorEncoding::kConstant) lhs.Flatten(count);
            if (rhs.Encoding() == vector::VectorEncoding::kConstant) rhs.Flatten(count);

            const uint8_t* lptr = lhs.Data<uint8_t>();
            const uint8_t* rptr = rhs.Data<uint8_t>();
            uint8_t* dst = out.MutableData<uint8_t>();
            out.Validity().SetAllValid();

            if (n.bool_op == opt::BoolOp::kAnd) {
                for (size_t i = 0; i < count; ++i) {
                    const bool lv = lhs.IsValid(i);
                    const bool rv = rhs.IsValid(i);
                    if ((lv && lptr[i] == 0) || (rv && rptr[i] == 0)) {
                        dst[i] = 0;
                    } else if (lv && rv) {
                        dst[i] = (lptr[i] != 0 && rptr[i] != 0) ? 1 : 0;
                    } else {
                        dst[i] = 0;
                        out.Validity().SetInvalid(i);
                    }
                }
            } else {
                for (size_t i = 0; i < count; ++i) {
                    const bool lv = lhs.IsValid(i);
                    const bool rv = rhs.IsValid(i);
                    if ((lv && lptr[i] != 0) || (rv && rptr[i] != 0)) {
                        dst[i] = 1;
                    } else if (lv && rv) {
                        dst[i] = 0;
                    } else {
                        dst[i] = 0;
                        out.Validity().SetInvalid(i);
                    }
                }
            }
            return;
        }
    }
}

void ExprEvaluator::Evaluate(const vector::DataChunk& input, vector::ColumnVector& out) {
    if (expr_.Empty()) {
        return;
    }
    const size_t count = input.RawSize();
    EnsureScratch(std::max(count, input.Capacity()));
    const size_t root = expr_.Nodes().size() - 1;
    EvalNode(root, input, count);
    scratch_[root].CopyTo(out, nullptr, count);
}

size_t ExprEvaluator::EvaluateFilter(const vector::DataChunk& input,
                                     vector::SelectionVector& out_sel) {
    if (expr_.Empty()) {
        out_sel.ResetIdentity(input.Size());
        return input.Size();
    }

    const size_t count = input.RawSize();
    EnsureScratch(std::max(count, input.Capacity()));
    const size_t root = expr_.Nodes().size() - 1;
    EvalNode(root, input, count);

    const auto& res = scratch_[root];
    uint16_t* dst = out_sel.MutableData();
    size_t matched = 0;

    if (res.Encoding() == vector::VectorEncoding::kConstant) {
        if (res.IsValid(0) && res.Data<uint8_t>()[0] != 0) {
            if (input.HasSelection()) {
                for (size_t i = 0; i < input.Size(); ++i) {
                    dst[matched++] = input.Selection()[i];
                }
            } else {
                for (size_t i = 0; i < count; ++i) {
                    dst[matched++] = static_cast<uint16_t>(i);
                }
            }
        }
        out_sel.SetCount(matched);
        return matched;
    }

    const uint8_t* vals = res.Data<uint8_t>();
    if (input.HasSelection()) {
        const auto& in_sel = input.Selection();
        for (size_t i = 0; i < input.Size(); ++i) {
            const uint16_t row = in_sel[i];
            if (res.IsValid(row) && vals[row] != 0) {
                dst[matched++] = row;
            }
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            if (res.IsValid(i) && vals[i] != 0) {
                dst[matched++] = static_cast<uint16_t>(i);
            }
        }
    }
    out_sel.SetCount(matched);
    return matched;
}

}  // namespace vec::expr
