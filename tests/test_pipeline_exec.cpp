#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "opt/ir/plan_builder.hpp"
#include "opt/optimizer/optimizer.hpp"
#include "opt/properties/physical_props.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/exec/operators.hpp"
#include "vec/exec/pipeline.hpp"
#include "vec/exec/plan_lowering.hpp"
#include "vec/storage/table.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::exec;
using namespace vec::storage;
using namespace vec::vector;

TEST(PipelineExecTest, ZoneMapPruningAndScanFilterProjectSortLimit) {
    TableSchema schema{"items",
                       {
                           {"id", LogicalType::kInt64},
                           {"cat", LogicalType::kString},
                           {"price", LogicalType::kFloat64},
                       }};
    auto table = std::make_shared<Table>(schema);
    // 2 RowGroups: RG0 has id [0..65535], RG1 has id [65536..69999]
    constexpr size_t kRows = 70000;
    for (size_t i = 0; i < kRows; ++i) {
        table->AppendRow({
            ScalarValue{static_cast<int64_t>(i)},
            ScalarValue{StringView::MakeInline((i % 2 == 0) ? "A" : "B")},
            ScalarValue{static_cast<double>(i) * 1.5},
        });
    }

    Catalog cat;
    auto th = cat.RegisterTable(table);
    cat.AnalyzeAll();

    auto c_id = *cat.FindColumn(th, "id");
    auto c_cat = *cat.FindColumn(th, "cat");
    auto c_price = *cat.FindColumn(th, "price");

    opt::ColumnId opt_id = cat.ToOptColumnId(c_id);
    opt::ColumnId opt_cat = cat.ToOptColumnId(c_cat);
    opt::ColumnId opt_price = cat.ToOptColumnId(c_price);

    // Verify SeqScanSource directly skips RG0 when filtering id >= 66000
    SeqScanSource scan_src(table, {0, 2}, {opt_id, opt_price},
                           {ZoneMapPredicate{0, opt::CompOp::kGe, ScalarValue{int64_t{66000}}}});
    DataChunk tmp;
    tmp.Initialize(scan_src.OutputTypes());
    size_t scanned_rows = 0;
    while (scan_src.NextChunk(tmp)) {
        scanned_rows += tmp.Size();
        tmp.Reset();
    }
    EXPECT_EQ(scan_src.RowGroupsSkipped(), 1u);
    EXPECT_EQ(scanned_rows, kRows - kRowGroupSize);

    // End-to-end through libopt Optimizer with required SortOrder (descending price) + LIMIT 5
    opt::PlanBuilder builder(cat.OptCatalog());
    auto pred = opt::ScalarExpr::MakeAnd(
        opt::ScalarExpr::MakeComp(opt::CompOp::kGe, opt::ScalarExpr::MakeCol(opt_id),
                                  opt::ScalarExpr::MakeInt(69900)),
        opt::ScalarExpr::MakeComp(opt::CompOp::kEq, opt::ScalarExpr::MakeCol(opt_cat),
                                  opt::ScalarExpr::MakeString("A")));
    auto logical = builder.Project(builder.Filter(builder.Scan(cat.ToOptTableId(th)), pred),
                                   {opt_id, opt_price});

    opt::PropertySet req_props;
    req_props.sort_order.push_back(opt::SortSpec{opt_price, opt::SortDirection::kDesc});

    opt::Optimizer optimizer(cat.OptCatalog());
    auto opt_res = optimizer.Optimize(logical, req_props);
    ASSERT_NE(opt_res.best_plan, nullptr);

    std::string explain = ExplainPlan(cat, logical, opt_res.best_plan);
    EXPECT_NE(explain.find("== Logical Plan =="), std::string::npos);
    EXPECT_NE(explain.find("== Physical Plan =="), std::string::npos);
    EXPECT_NE(explain.find("Sort("), std::string::npos);

    auto res = ExecutePlan(cat, opt_res.best_plan, 5);
    ASSERT_EQ(res.TotalRows(), 5u);
    // Highest even ids < 70000: 69998, 69996, 69994, 69992, 69990
    for (size_t r = 0; r < 5; ++r) {
        const int64_t expected_id = 69998 - static_cast<int64_t>(r * 2);
        EXPECT_EQ(std::get<int64_t>(res.GetValue(r, 0)), expected_id);
        EXPECT_DOUBLE_EQ(std::get<double>(res.GetValue(r, 1)),
                         static_cast<double>(expected_id) * 1.5);
    }
}

TEST(PipelineExecTest, HashAggregateAndStreamAggregateEquivalence) {
    TableSchema schema{"sales",
                       {
                           {"grp", LogicalType::kString},
                           {"qty", LogicalType::kInt64},
                           {"amt", LogicalType::kFloat64},
                       }};
    auto table = std::make_shared<Table>(schema);

    struct Row {
        std::string grp;
        int64_t qty;
        double amt;
    };
    std::vector<Row> input_rows = {
        {"A", 10, 100.0},
        {"A", 20, 200.0},
        {"B", 5, 50.0},
        {"B", 15, 150.0},
        {"B", 25, 250.0},
        {"C", 40, 400.0},
    };
    for (const auto& r : input_rows) {
        table->AppendRow({
            ScalarValue{StringView::MakeInline(r.grp)},
            ScalarValue{r.qty},
            ScalarValue{r.amt},
        });
    }

    Catalog cat;
    auto th = cat.RegisterTable(table);
    cat.AnalyzeAll();

    opt::ColumnId opt_grp = cat.ToOptColumnId(*cat.FindColumn(th, "grp"));
    opt::ColumnId opt_qty = cat.ToOptColumnId(*cat.FindColumn(th, "qty"));
    opt::ColumnId opt_amt = cat.ToOptColumnId(*cat.FindColumn(th, "amt"));

    // Output column IDs for aggregates (synthetic IDs beyond catalog)
    opt::ColumnId out_cnt{1000};
    opt::ColumnId out_sum{1001};
    opt::ColumnId out_min{1002};
    opt::ColumnId out_max{1003};
    opt::ColumnId out_avg{1004};

    std::vector<opt::AggExpr> aggs = {
        {opt::AggFuncType::kCount, opt_qty, out_cnt},
        {opt::AggFuncType::kSum, opt_amt, out_sum},
        {opt::AggFuncType::kMin, opt_qty, out_min},
        {opt::AggFuncType::kMax, opt_qty, out_max},
        {opt::AggFuncType::kAvg, opt_amt, out_avg},
    };

    // 1. Run via libopt Optimizer (chooses HashAggregate or StreamAggregate)
    opt::PlanBuilder builder(cat.OptCatalog());
    auto logical = builder.Aggregate(builder.Scan(cat.ToOptTableId(th)), {opt_grp}, aggs);
    opt::Optimizer optimizer(cat.OptCatalog());
    auto opt_res = optimizer.Optimize(logical);
    ASSERT_NE(opt_res.best_plan, nullptr);

    auto hash_res = ExecutePlan(cat, opt_res.best_plan);
    ASSERT_EQ(hash_res.TotalRows(), 3u);

    std::map<std::string, std::tuple<int64_t, double, int64_t, int64_t, double>> by_grp;
    for (size_t r = 0; r < hash_res.TotalRows(); ++r) {
        std::string g = std::get<StringView>(hash_res.GetValue(r, 0)).ToString();
        by_grp[g] = {
            std::get<int64_t>(hash_res.GetValue(r, 1)),
            std::get<double>(hash_res.GetValue(r, 2)),
            std::get<int64_t>(hash_res.GetValue(r, 3)),
            std::get<int64_t>(hash_res.GetValue(r, 4)),
            std::get<double>(hash_res.GetValue(r, 5)),
        };
    }

    EXPECT_EQ(std::get<0>(by_grp["A"]), 2);
    EXPECT_DOUBLE_EQ(std::get<1>(by_grp["A"]), 300.0);
    EXPECT_EQ(std::get<2>(by_grp["A"]), 10);
    EXPECT_EQ(std::get<3>(by_grp["A"]), 20);
    EXPECT_DOUBLE_EQ(std::get<4>(by_grp["A"]), 150.0);

    EXPECT_EQ(std::get<0>(by_grp["B"]), 3);
    EXPECT_DOUBLE_EQ(std::get<1>(by_grp["B"]), 450.0);
    EXPECT_EQ(std::get<2>(by_grp["B"]), 5);
    EXPECT_EQ(std::get<3>(by_grp["B"]), 25);
    EXPECT_DOUBLE_EQ(std::get<4>(by_grp["B"]), 150.0);

    EXPECT_EQ(std::get<0>(by_grp["C"]), 1);
    EXPECT_DOUBLE_EQ(std::get<1>(by_grp["C"]), 400.0);
    EXPECT_EQ(std::get<2>(by_grp["C"]), 40);
    EXPECT_EQ(std::get<3>(by_grp["C"]), 40);
    EXPECT_DOUBLE_EQ(std::get<4>(by_grp["C"]), 400.0);

    // 2. Force StreamAggregate (input is already sorted by grp: A, A, B, B, B, C)
    auto scan_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::SeqScan{cat.ToOptTableId(th)}, opt::GroupId{0}, opt::ExprId{0}, 1.0, 6.0, {}});
    auto stream_agg_node = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::StreamAggregate{{opt_grp}, aggs},
        opt::GroupId{1},
        opt::ExprId{1},
        2.0,
        3.0,
        {scan_node}});

    auto stream_res = ExecutePlan(cat, stream_agg_node);
    ASSERT_EQ(stream_res.TotalRows(), 3u);
    for (size_t r = 0; r < stream_res.TotalRows(); ++r) {
        std::string g = std::get<StringView>(stream_res.GetValue(r, 0)).ToString();
        EXPECT_EQ(std::get<int64_t>(stream_res.GetValue(r, 1)), std::get<0>(by_grp[g]));
        EXPECT_DOUBLE_EQ(std::get<double>(stream_res.GetValue(r, 2)), std::get<1>(by_grp[g]));
        EXPECT_EQ(std::get<int64_t>(stream_res.GetValue(r, 3)), std::get<2>(by_grp[g]));
        EXPECT_EQ(std::get<int64_t>(stream_res.GetValue(r, 4)), std::get<3>(by_grp[g]));
        EXPECT_DOUBLE_EQ(std::get<double>(stream_res.GetValue(r, 5)), std::get<4>(by_grp[g]));
    }
}

}  // namespace
