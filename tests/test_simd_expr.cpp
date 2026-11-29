#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

#include "opt/ir/scalar_expr.hpp"
#include "vec/expr/expr_evaluator.hpp"
#include "vec/expr/simd_ops.hpp"
#include "vec/vector/data_chunk.hpp"

namespace {

using namespace vec::expr;
using namespace vec::vector;

struct BackendGuard {
    ~BackendGuard() { SetForcedBackend(std::nullopt); }
};

std::vector<SimdBackend> AvailableBackends() {
    std::vector<SimdBackend> list{SimdBackend::kScalar};
    const auto detected = DetectCpuBackend();
    if (detected == SimdBackend::kAvx2 || detected == SimdBackend::kAvx512) {
        list.push_back(SimdBackend::kAvx2);
    }
    if (detected == SimdBackend::kAvx512) {
        list.push_back(SimdBackend::kAvx512);
    }
    return list;
}

TEST(SimdOpsTest, DifferentialCompareArithHashAndReduce) {
    BackendGuard guard;
    const auto backends = AvailableBackends();
    std::mt19937_64 rng(987654321);

    for (size_t count : {size_t{1}, size_t{7}, size_t{15}, size_t{64}, size_t{1024}}) {
        std::vector<int64_t> ia(count), ib(count);
        std::vector<double> fa(count), fb(count);
        for (size_t i = 0; i < count; ++i) {
            ia[i] = static_cast<int64_t>((rng() % 200001)) - 100000;
            ib[i] = static_cast<int64_t>((rng() % 200001)) - 100000;
            if (ib[i] == 0) ib[i] = 1;
            fa[i] = static_cast<double>(ia[i]) * 0.125;
            fb[i] = static_cast<double>(ib[i]) * 0.25;
        }

        // 1. FilterCompareInt64 & Const
        for (opt::CompOp op : {opt::CompOp::kEq, opt::CompOp::kNe, opt::CompOp::kLt,
                               opt::CompOp::kLe, opt::CompOp::kGt, opt::CompOp::kGe}) {
            std::vector<uint16_t> ref_sel(count), test_sel(count);
            SetForcedBackend(SimdBackend::kScalar);
            const size_t ref_n = FilterCompareInt64(ia.data(), ib.data(), count, op, ref_sel.data());
            const size_t ref_cn =
                FilterCompareInt64Const(ia.data(), ia[0], count, op, test_sel.data());
            std::vector<uint16_t> ref_csel(test_sel.begin(), test_sel.begin() + ref_cn);

            for (SimdBackend b : backends) {
                SetForcedBackend(b);
                std::vector<uint16_t> out(count);
                const size_t n = FilterCompareInt64(ia.data(), ib.data(), count, op, out.data());
                ASSERT_EQ(n, ref_n) << BackendName(b) << " count=" << count;
                for (size_t i = 0; i < n; ++i) {
                    EXPECT_EQ(out[i], ref_sel[i]);
                }

                const size_t cn =
                    FilterCompareInt64Const(ia.data(), ia[0], count, op, out.data());
                ASSERT_EQ(cn, ref_cn);
                for (size_t i = 0; i < cn; ++i) {
                    EXPECT_EQ(out[i], ref_csel[i]);
                }
            }
        }

        // 2. FilterCompareFloat64 & Const
        for (opt::CompOp op : {opt::CompOp::kEq, opt::CompOp::kNe, opt::CompOp::kLt,
                               opt::CompOp::kLe, opt::CompOp::kGt, opt::CompOp::kGe}) {
            std::vector<uint16_t> ref_sel(count);
            SetForcedBackend(SimdBackend::kScalar);
            const size_t ref_n =
                FilterCompareFloat64(fa.data(), fb.data(), count, op, ref_sel.data());

            for (SimdBackend b : backends) {
                SetForcedBackend(b);
                std::vector<uint16_t> out(count);
                const size_t n =
                    FilterCompareFloat64(fa.data(), fb.data(), count, op, out.data());
                ASSERT_EQ(n, ref_n);
                for (size_t i = 0; i < n; ++i) {
                    EXPECT_EQ(out[i], ref_sel[i]);
                }
            }
        }

        // 3. ArithInt64 & ArithFloat64
        for (opt::ArithOp op :
             {opt::ArithOp::kAdd, opt::ArithOp::kSub, opt::ArithOp::kMul, opt::ArithOp::kDiv}) {
            std::vector<int64_t> ref_i(count), out_i(count);
            std::vector<double> ref_f(count), out_f(count);
            SetForcedBackend(SimdBackend::kScalar);
            ArithInt64(ia.data(), ib.data(), ref_i.data(), count, op);
            ArithFloat64(fa.data(), fb.data(), ref_f.data(), count, op);

            for (SimdBackend b : backends) {
                SetForcedBackend(b);
                ArithInt64(ia.data(), ib.data(), out_i.data(), count, op);
                ArithFloat64(fa.data(), fb.data(), out_f.data(), count, op);
                EXPECT_EQ(out_i, ref_i) << BackendName(b);
                for (size_t i = 0; i < count; ++i) {
                    EXPECT_DOUBLE_EQ(out_f[i], ref_f[i]) << BackendName(b);
                }
            }
        }

        // 4. Bit-identical 64-bit Hashing
        std::vector<uint64_t> ref_h(count), out_h(count);
        SetForcedBackend(SimdBackend::kScalar);
        HashInt64(ia.data(), ref_h.data(), count);
        for (SimdBackend b : backends) {
            SetForcedBackend(b);
            HashInt64(ia.data(), out_h.data(), count);
            EXPECT_EQ(out_h, ref_h) << BackendName(b);
        }

        // 5. Reductions
        SetForcedBackend(SimdBackend::kScalar);
        size_t vc_ref = 0;
        const int64_t sum_ref = ReduceSumInt64(ia.data(), nullptr, count, vc_ref);
        for (SimdBackend b : backends) {
            SetForcedBackend(b);
            size_t vc = 0;
            const int64_t sum = ReduceSumInt64(ia.data(), nullptr, count, vc);
            EXPECT_EQ(vc, vc_ref);
            EXPECT_EQ(sum, sum_ref);
        }
    }
}

TEST(ExprEvaluatorTest, ArithmeticNullsAndFilterAcrossBackends) {
    BackendGuard guard;

    const opt::ColumnId col_a{0};
    const opt::ColumnId col_b{1};
    const opt::ColumnId col_s{2};

    DataChunk chunk;
    chunk.Initialize({DataType::kInt64, DataType::kFloat64, DataType::kString});
    constexpr size_t kRows = 128;
    for (size_t i = 0; i < kRows; ++i) {
        if (i % 10 == 0) {
            chunk.Column(0).SetValue(i, std::monostate{});
        } else {
            chunk.Column(0).SetValue(i, static_cast<int64_t>(i));
        }
        chunk.Column(1).SetValue(i, static_cast<double>(i) * 0.5);
        chunk.Column(2).SetValue(i, StringView::MakeInline((i % 2 == 0) ? "MAIL" : "SHIP"));
    }
    chunk.SetCardinality(kRows);

    // Project: (a * 2) + b
    auto arith_expr = opt::ScalarExpr::MakeArith(
        opt::ArithOp::kAdd,
        opt::ScalarExpr::MakeArith(opt::ArithOp::kMul, opt::ScalarExpr::MakeCol(col_a),
                                   opt::ScalarExpr::MakeInt(2)),
        opt::ScalarExpr::MakeCol(col_b));
    auto compiled_arith = CompiledExpr::Compile(
        arith_expr, {col_a, col_b, col_s}, {DataType::kInt64, DataType::kFloat64, DataType::kString});

    // Filter: (a >= 20 AND a < 100) AND (s = 'MAIL' OR b IS NULL)
    auto pred = opt::ScalarExpr::MakeAnd(
        opt::ScalarExpr::MakeAnd(
            opt::ScalarExpr::MakeComp(opt::CompOp::kGe, opt::ScalarExpr::MakeCol(col_a),
                                      opt::ScalarExpr::MakeInt(20)),
            opt::ScalarExpr::MakeComp(opt::CompOp::kLt, opt::ScalarExpr::MakeCol(col_a),
                                      opt::ScalarExpr::MakeInt(100))),
        opt::ScalarExpr::MakeOr(
            opt::ScalarExpr::MakeComp(opt::CompOp::kEq, opt::ScalarExpr::MakeCol(col_s),
                                      opt::ScalarExpr::MakeString("MAIL")),
            opt::ScalarExpr::MakeIsNull(opt::ScalarExpr::MakeCol(col_b), false)));
    auto compiled_pred = CompiledExpr::Compile(
        pred, {col_a, col_b, col_s}, {DataType::kInt64, DataType::kFloat64, DataType::kString});

    for (SimdBackend b : AvailableBackends()) {
        SetForcedBackend(b);

        ExprEvaluator arith_eval(compiled_arith);
        ColumnVector out(DataType::kFloat64);
        arith_eval.Evaluate(chunk, out);
        for (size_t i = 0; i < kRows; ++i) {
            if (i % 10 == 0) {
                EXPECT_FALSE(out.IsValid(i));
            } else {
                EXPECT_TRUE(out.IsValid(i));
                const double expected =
                    static_cast<double>(i * 2) + static_cast<double>(i) * 0.5;
                EXPECT_DOUBLE_EQ(out.Data<double>()[i], expected);
            }
        }

        ExprEvaluator pred_eval(compiled_pred);
        SelectionVector sel;
        const size_t matched = pred_eval.EvaluateFilter(chunk, sel);
        // Expected: i in [20..99], i % 10 != 0, i % 2 == 0 => even numbers in [20..99] except
        // multiples of 10 (20,30,40,50,60,70,80,90) -> 40 even - 8 = 32 rows.
        EXPECT_EQ(matched, 32u) << BackendName(b);
        for (size_t k = 0; k < matched; ++k) {
            const uint16_t r = sel[k];
            EXPECT_GE(r, 20u);
            EXPECT_LT(r, 100u);
            EXPECT_NE(r % 10, 0u);
            EXPECT_EQ(r % 2, 0u);
        }
    }
}

}  // namespace
