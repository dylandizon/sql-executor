#include "vec/calib/calibrator.hpp"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <memory>
#include <sstream>
#include <vector>

#include "opt/ir/operators.hpp"
#include "opt/ir/plan_node.hpp"
#include "opt/ir/scalar_expr.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/exec/plan_lowering.hpp"
#include "vec/exec/telemetry.hpp"
#include "vec/storage/table.hpp"
#include "vec/vector/types.hpp"

namespace vec::calib {

namespace {

using namespace vec::catalog;
using namespace vec::exec;
using namespace vec::storage;
using namespace vec::vector;

std::shared_ptr<Table> BuildSyntheticTable(const std::string& name, size_t n_rows) {
    TableSchema schema;
    schema.table_name = name;
    schema.columns = {
        {"k", LogicalType::kInt64},
        {"val", LogicalType::kFloat64},
        {"grp", LogicalType::kInt64},
    };
    auto tbl = std::make_shared<Table>(schema);
    size_t remaining = n_rows;
    size_t idx = 0;
    while (remaining > 0) {
        const size_t rg_rows = std::min(kRowGroupSize, remaining);
        auto rg = std::make_unique<RowGroup>(schema, rg_rows);
        for (size_t r = 0; r < rg_rows; ++r, ++idx) {
            rg->WriteValue(0, r, ScalarValue{static_cast<int64_t>(idx)});
            rg->WriteValue(1, r, ScalarValue{static_cast<double>((idx * 17) % 1000) * 0.5});
            rg->WriteValue(2, r, ScalarValue{static_cast<int64_t>(idx % 16)});
        }
        rg->SetRowCount(rg_rows);
        tbl->AppendRowGroup(std::move(rg));
        remaining -= rg_rows;
    }
    return tbl;
}

opt::PhysicalPlanNodePtr MakeNode(opt::PhysicalOp op,
                                  std::vector<opt::PhysicalPlanNodePtr> children = {}) {
    return std::make_shared<opt::PhysicalPlanNode>(
        opt::PhysicalPlanNode{std::move(op), opt::GroupId{0}, opt::ExprId{0}, 1.0, 1.0,
                              std::move(children)});
}

uint64_t ExtractOperatorNs(const PlanProfile& profile, const std::string& target_op) {
    uint64_t op_ns = 0;
    for (const auto& m : profile.nodes) {
        if (m->operator_name == target_op) {
            op_ns += m->wall_time_ns.load(std::memory_order_relaxed);
        }
    }
    if (op_ns > 0) return op_ns;
    return std::max<uint64_t>(1, profile.total_wall_time_ns);
}

CalibrationSample MeasurePlan(const Catalog& cat, const opt::PhysicalPlanNodePtr& plan,
                              const std::string& op_name, size_t input_rows, size_t right_rows,
                              double selectivity, const CalibrationConfig& cfg) {
    for (size_t w = 0; w < cfg.warmup_runs; ++w) {
        auto qr = ExecutePlan(cat, plan, std::nullopt, {}, 1, nullptr);
        (void)qr;
    }

    const size_t runs = std::max<size_t>(1, cfg.measure_runs);
    std::vector<uint64_t> timings;
    timings.reserve(runs);
    size_t output_rows = 0;

    for (size_t r = 0; r < runs; ++r) {
        PlanProfile profile;
        const auto t0 = std::chrono::steady_clock::now();
        auto qr = ExecutePlan(cat, plan, std::nullopt, {}, 1, &profile);
        const auto t1 = std::chrono::steady_clock::now();
        if (profile.total_wall_time_ns == 0) {
            profile.total_wall_time_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        }
        output_rows = qr.TotalRows();
        timings.push_back(ExtractOperatorNs(profile, op_name));
    }

    std::sort(timings.begin(), timings.end());
    const uint64_t median_ns = timings[timings.size() / 2];

    return CalibrationSample{
        .op_name = op_name,
        .input_rows = input_rows,
        .right_rows = right_rows,
        .output_rows = output_rows,
        .selectivity = selectivity,
        .wall_time_ns = median_ns,
    };
}

}  // namespace

std::vector<CalibrationSample> RunCalibrationSweep(const CalibrationConfig& cfg) {
    std::vector<CalibrationSample> samples;

    for (size_t n : cfg.cardinalities) {
        if (n == 0) continue;

        Catalog cat;
        auto t_left = BuildSyntheticTable("calib_left", n);
        auto t_right = BuildSyntheticTable("calib_right", n);
        auto h_left = cat.RegisterTable(t_left);
        auto h_right = cat.RegisterTable(t_right);

        auto c_lk = *cat.FindColumn(h_left, "k");
        auto c_lval = *cat.FindColumn(h_left, "val");
        auto c_lgrp = *cat.FindColumn(h_left, "grp");
        auto h_idx = cat.RegisterIndex(h_left, "idx_calib_left_k", {c_lk});
        cat.AnalyzeAll();

        const opt::TableId opt_left = cat.ToOptTableId(h_left);
        const opt::TableId opt_right = cat.ToOptTableId(h_right);
        const opt::IndexId opt_idx = cat.ToOptIndexId(h_idx);

        const opt::ColumnId lk = cat.ToOptColumnId(c_lk);
        const opt::ColumnId lval = cat.ToOptColumnId(c_lval);
        const opt::ColumnId lgrp = cat.ToOptColumnId(c_lgrp);
        const opt::ColumnId rk = cat.ToOptColumnId(*cat.FindColumn(h_right, "k"));
        const opt::ColumnId rval = cat.ToOptColumnId(*cat.FindColumn(h_right, "val"));

        auto seq_left = MakeNode(opt::SeqScan{opt_left});
        auto seq_right = MakeNode(opt::SeqScan{opt_right});

        // 1. SeqScan
        samples.push_back(MeasurePlan(cat, MakeNode(opt::Project{{lk, lval}}, {seq_left}),
                                      "SeqScan", n, 0, 1.0, cfg));

        // 2. IndexScan & 3. Filter across selectivities
        for (double sel : cfg.selectivities) {
            const int64_t cutoff = static_cast<int64_t>(static_cast<double>(n) * sel);
            auto pred = opt::ScalarExpr::MakeComp(opt::CompOp::kLt, opt::ScalarExpr::MakeCol(lk),
                                                  opt::ScalarExpr::MakeInt(cutoff));

            auto idx_scan = MakeNode(opt::IndexScan{opt_left, opt_idx, pred});
            samples.push_back(MeasurePlan(cat, MakeNode(opt::Project{{lk, lval}}, {idx_scan}),
                                          "IndexScan", n, 0, sel, cfg));

            auto flt = MakeNode(opt::Filter{pred}, {seq_left});
            samples.push_back(MeasurePlan(cat, MakeNode(opt::Project{{lk, lval}}, {flt}),
                                          "Filter", n, 0, sel, cfg));
        }

        // 4. HashJoin
        auto join_cond =
            opt::ScalarExpr::MakeEq(opt::ScalarExpr::MakeCol(lk), opt::ScalarExpr::MakeCol(rk));
        auto hj = MakeNode(opt::HashJoin{opt::JoinType::kInner, join_cond}, {seq_left, seq_right});
        samples.push_back(MeasurePlan(cat, MakeNode(opt::Project{{lk, rval}}, {hj}),
                                      "HashJoin", n, n, 1.0, cfg));

        // 5. SortMergeJoin
        auto sort_l = MakeNode(opt::Sort{{{lk, true}}}, {seq_left});
        auto sort_r = MakeNode(opt::Sort{{{rk, true}}}, {seq_right});
        auto smj = MakeNode(opt::SortMergeJoin{opt::JoinType::kInner, join_cond, {lk}, {rk}},
                            {sort_l, sort_r});
        samples.push_back(MeasurePlan(cat, MakeNode(opt::Project{{lk, rval}}, {smj}),
                                      "SortMergeJoin", n, n, 1.0, cfg));

        // 6. NestedLoopJoin (capped for O(N^2) runtime safety)
        const size_t nlj_n = std::min(n, cfg.nlj_max_rows);
        if (nlj_n == n) {
            auto nlj = MakeNode(opt::NestedLoopJoin{opt::JoinType::kInner, join_cond},
                                {seq_left, seq_right});
            samples.push_back(MeasurePlan(cat, MakeNode(opt::Project{{lk, rval}}, {nlj}),
                                          "NestedLoopJoin", n, n, 1.0, cfg));
        } else {
            Catalog nlj_cat;
            auto nl_l = nlj_cat.RegisterTable(BuildSyntheticTable("nlj_l", nlj_n));
            auto nl_r = nlj_cat.RegisterTable(BuildSyntheticTable("nlj_r", nlj_n));
            nlj_cat.AnalyzeAll();
            auto nl_lk = nlj_cat.ToOptColumnId(*nlj_cat.FindColumn(nl_l, "k"));
            auto nl_rk = nlj_cat.ToOptColumnId(*nlj_cat.FindColumn(nl_r, "k"));
            auto nl_rval = nlj_cat.ToOptColumnId(*nlj_cat.FindColumn(nl_r, "val"));
            auto nl_cond = opt::ScalarExpr::MakeEq(opt::ScalarExpr::MakeCol(nl_lk),
                                                   opt::ScalarExpr::MakeCol(nl_rk));
            auto nlj = MakeNode(
                opt::NestedLoopJoin{opt::JoinType::kInner, nl_cond},
                {MakeNode(opt::SeqScan{nlj_cat.ToOptTableId(nl_l)}),
                 MakeNode(opt::SeqScan{nlj_cat.ToOptTableId(nl_r)})});
            samples.push_back(MeasurePlan(nlj_cat, MakeNode(opt::Project{{nl_lk, nl_rval}}, {nlj}),
                                          "NestedLoopJoin", nlj_n, nlj_n, 1.0, cfg));
        }

        // 7. Sort
        auto sort_val = MakeNode(opt::Sort{{{lval, true}}}, {seq_left});
        samples.push_back(MeasurePlan(cat, MakeNode(opt::Project{{lk, lval}}, {sort_val}),
                                      "Sort", n, 0, 1.0, cfg));

        // 8. HashAggregate
        std::vector<opt::AggExpr> aggs = {
            {opt::AggFuncType::kSum, lval, opt::ColumnId{1000}},
            {opt::AggFuncType::kCount, lk, opt::ColumnId{1001}},
        };
        auto hash_agg = MakeNode(opt::HashAggregate{{lgrp}, aggs}, {seq_left});
        samples.push_back(MeasurePlan(cat, hash_agg, "HashAggregate", n, 0, 1.0, cfg));

        // 9. StreamAggregate
        auto sort_grp = MakeNode(opt::Sort{{{lgrp, true}}}, {seq_left});
        auto stream_agg = MakeNode(opt::StreamAggregate{{lgrp}, aggs}, {sort_grp});
        samples.push_back(MeasurePlan(cat, stream_agg, "StreamAggregate", n, 0, 1.0, cfg));
    }

    return samples;
}

std::string FormatCalibrationTable(const std::vector<CalibrationSample>& samples) {
    std::ostringstream oss;
    oss << std::left << std::setw(18) << "Operator" << std::right << std::setw(10) << "InRows"
        << std::setw(10) << "RightRows" << std::setw(10) << "OutRows" << std::setw(12)
        << "Selectivity" << std::setw(15) << "WallTime (ns)" << std::setw(12) << "Time (ms)\n";
    oss << std::string(87, '-') << "\n";

    for (const auto& s : samples) {
        oss << std::left << std::setw(18) << s.op_name << std::right << std::setw(10)
            << s.input_rows << std::setw(10) << s.right_rows << std::setw(10) << s.output_rows
            << std::setw(12) << std::fixed << std::setprecision(2) << s.selectivity
            << std::setw(15) << s.wall_time_ns << std::setw(12) << std::setprecision(3)
            << (static_cast<double>(s.wall_time_ns) / 1e6) << "\n";
    }
    oss << std::string(87, '-') << "\n";
    oss << "Total samples: " << samples.size() << "\n";
    return oss.str();
}

}  // namespace vec::calib
