#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

#include "opt/ir/operators.hpp"
#include "opt/ir/plan_node.hpp"
#include "opt/ir/scalar_expr.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/exec/plan_serializer.hpp"
#include "vec/sql/engine.hpp"
#include "vec/storage/loader.hpp"
#include "vec/storage/table.hpp"
#include "vec/storage/types_util.hpp"

namespace {

using namespace vec::catalog;
using namespace vec::exec;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

TEST(PlanSerializerTest, All10OperatorsAndScalarExprRoundTrip) {
    auto c0 = opt::ScalarExpr::MakeCol(opt::ColumnId{0});
    auto c1 = opt::ScalarExpr::MakeCol(opt::ColumnId{1});

    auto complex_pred = opt::ScalarExpr::MakeAnd(
        opt::ScalarExpr::MakeComp(
            opt::CompOp::kGe,
            opt::ScalarExpr::MakeArith(opt::ArithOp::kAdd, c0, opt::ScalarExpr::MakeInt(5)),
            opt::ScalarExpr::MakeFloat(10.5)),
        opt::ScalarExpr::MakeOr(
            opt::ScalarExpr::MakeIsNull(c1, true),
            opt::ScalarExpr::MakeComp(opt::CompOp::kEq, c1, opt::ScalarExpr::MakeString("OK"))));

    auto s1 = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::SeqScan{opt::TableId{0}}, opt::GroupId{1}, opt::ExprId{1}, 10.0, 100.0, {}});
    auto s2 = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::IndexScan{opt::TableId{1}, opt::IndexId{0}, complex_pred},
        opt::GroupId{2},
        opt::ExprId{2},
        5.0,
        20.0,
        {}});
    auto flt = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::Filter{complex_pred}, opt::GroupId{3}, opt::ExprId{3}, 12.0, 50.0, {s1}});
    auto prj = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::Project{{opt::ColumnId{0}, opt::ColumnId{1}}},
        opt::GroupId{4},
        opt::ExprId{4},
        13.0,
        50.0,
        {flt}});

    auto eq = opt::ScalarExpr::MakeEq(c0, c1);
    auto hj = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::HashJoin{opt::JoinType::kInner, eq}, opt::GroupId{5}, opt::ExprId{5}, 25.0, 30.0, {prj, s2}});
    auto smj = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::SortMergeJoin{opt::JoinType::kLeft, eq, {opt::ColumnId{0}}, {opt::ColumnId{1}}},
        opt::GroupId{6},
        opt::ExprId{6},
        30.0,
        30.0,
        {hj, s1}});
    auto nlj = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::NestedLoopJoin{opt::JoinType::kInner, eq},
        opt::GroupId{7},
        opt::ExprId{7},
        50.0,
        30.0,
        {smj, s2}});

    std::vector<opt::AggExpr> aggs{{opt::AggFuncType::kSum, opt::ColumnId{0}, opt::ColumnId{2}}};
    auto hagg = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::HashAggregate{{opt::ColumnId{1}}, aggs},
        opt::GroupId{8},
        opt::ExprId{8},
        55.0,
        10.0,
        {nlj}});
    auto sagg = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::StreamAggregate{{opt::ColumnId{1}}, aggs},
        opt::GroupId{9},
        opt::ExprId{9},
        60.0,
        10.0,
        {hagg}});
    auto srt = std::make_shared<opt::PhysicalPlanNode>(opt::PhysicalPlanNode{
        opt::Sort{{{opt::ColumnId{1}, false}}},
        opt::GroupId{10},
        opt::ExprId{10},
        65.0,
        10.0,
        {sagg}});

    std::string json1 = SerializePhysicalPlanJson(srt, {"col1", "sum0"}, 25);
    auto dp = DeserializePhysicalPlanJson(json1);
    ASSERT_NE(dp.plan, nullptr);
    ASSERT_EQ(dp.output_names, (std::vector<std::string>{"col1", "sum0"}));
    ASSERT_EQ(dp.limit, std::optional<size_t>{25});

    // Re-serialize and verify exact JSON equality (lossless round-trip)
    std::string json2 = SerializePhysicalPlanJson(dp.plan, dp.output_names, dp.limit);
    EXPECT_EQ(json1, json2);
}

TEST(PlanSerializerTest, DumpAndReplaySqlPlanIdenticalResults) {
    auto ord = std::make_shared<Table>(OrdersSchema());
    auto li = std::make_shared<Table>(LineitemSchema());

    for (int64_t k = 1; k <= 50; ++k) {
        ord->AppendRow({
            ScalarValue{k},
            ScalarValue{(k % 10) + 1},
            ScalarValue{StringView::MakeInline("O")},
            ScalarValue{static_cast<double>(k * 100)},
            ScalarValue{ParseDateEpochDays("1995-03-01")},
            ScalarValue{StringView::MakeInline("1-URGENT")},
            ScalarValue{StringView::MakeInline("Clerk#1")},
            ScalarValue{int64_t{0}},
            ScalarValue{StringView::MakeInline("o")},
        });
        li->AppendRow({
            ScalarValue{k},
            ScalarValue{int64_t{1}},
            ScalarValue{int64_t{1}},
            ScalarValue{int64_t{1}},
            ScalarValue{static_cast<double>((k % 10) + 1)},
            ScalarValue{static_cast<double>(k * 50)},
            ScalarValue{0.05},
            ScalarValue{0.02},
            ScalarValue{StringView::MakeInline((k % 2 == 0) ? "A" : "R")},
            ScalarValue{StringView::MakeInline("O")},
            ScalarValue{ParseDateEpochDays("1995-03-10")},
            ScalarValue{ParseDateEpochDays("1995-03-05")},
            ScalarValue{ParseDateEpochDays("1995-03-15")},
            ScalarValue{StringView::MakeInline("NONE")},
            ScalarValue{StringView::MakeInline("MAIL")},
            ScalarValue{StringView::MakeInline("c")},
        });
    }

    Catalog cat;
    cat.RegisterTable(ord);
    cat.RegisterTable(li);
    cat.AnalyzeAll();

    QueryEngine engine(cat, 2);
    const std::string sql =
        "SELECT l_returnflag, SUM(l_extendedprice) AS total_price, COUNT(*) AS cnt "
        "FROM orders, lineitem "
        "WHERE o_orderkey = l_orderkey AND l_quantity <= 5 "
        "GROUP BY l_returnflag "
        "ORDER BY l_returnflag ASC "
        "LIMIT 5;";

    auto direct = engine.ExecuteSql(sql);
    std::string plan_json = engine.DumpPlanJson(sql);
    auto replayed = engine.ExecutePlanJson(plan_json);

    ASSERT_EQ(replayed.column_names, direct.column_names);
    ASSERT_EQ(replayed.result.TotalRows(), direct.result.TotalRows());
    for (size_t r = 0; r < direct.result.TotalRows(); ++r) {
        EXPECT_EQ(replayed.result.GetValue(r, 0), direct.result.GetValue(r, 0));
        EXPECT_DOUBLE_EQ(std::get<double>(replayed.result.GetValue(r, 1)),
                         std::get<double>(direct.result.GetValue(r, 1)));
        EXPECT_EQ(replayed.result.GetValue(r, 2), direct.result.GetValue(r, 2));
    }
}

}  // namespace
