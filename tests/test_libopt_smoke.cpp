#include <gtest/gtest.h>

#include <iostream>
#include <string>

#include "opt/catalog/catalog.hpp"
#include "opt/ir/plan_builder.hpp"
#include "opt/optimizer/optimizer.hpp"
#include "vec/catalog/catalog_bridge.hpp"

TEST(LiboptSmokeTest, OptimizeScanFilterProject) {
    opt::Catalog catalog;
    auto tid = catalog.AddTable("lineitem", 6001215);
    auto col_qty = catalog.AddColumn(tid, "l_quantity", opt::DataType::kInt64,
                                     {.ndv = 50, .min_value = 1.0, .max_value = 50.0});
    auto col_price = catalog.AddColumn(tid, "l_extendedprice", opt::DataType::kFloat64,
                                       {.ndv = 900000, .min_value = 900.0, .max_value = 105000.0});

    opt::PlanBuilder builder(catalog);
    auto scan = builder.Scan(tid);
    auto pred = opt::ScalarExpr::MakeComp(opt::CompOp::kLt, opt::ScalarExpr::MakeCol(col_qty),
                                          opt::ScalarExpr::MakeInt(24));
    auto filter = builder.Filter(scan, pred);
    auto proj = builder.Project(filter, {col_qty, col_price});

    opt::Optimizer optimizer(catalog);
    auto result = optimizer.Optimize(proj);

    ASSERT_NE(result.best_plan, nullptr);
    EXPECT_GT(result.total_cost, 0.0);

    std::string formatted = vec::catalog::FormatPhysicalPlan(result.best_plan, &catalog);
    EXPECT_FALSE(formatted.empty());
    EXPECT_NE(formatted.find("SeqScan(lineitem)"), std::string::npos);

    std::cout << "[SmokeTest] Optimized Physical Plan (Scan->Filter->Project):\n"
              << formatted << std::endl;
}

TEST(LiboptSmokeTest, OptimizeJoinAndAggregate) {
    opt::Catalog catalog;
    auto orders_id = catalog.AddTable("orders", 1500000);
    auto o_orderkey = catalog.AddColumn(orders_id, "o_orderkey", opt::DataType::kInt64,
                                        {.ndv = 1500000, .min_value = 1.0, .max_value = 6000000.0});
    auto o_custkey = catalog.AddColumn(orders_id, "o_custkey", opt::DataType::kInt64,
                                       {.ndv = 100000, .min_value = 1.0, .max_value = 150000.0});

    auto lineitem_id = catalog.AddTable("lineitem", 6001215);
    auto l_orderkey = catalog.AddColumn(lineitem_id, "l_orderkey", opt::DataType::kInt64,
                                        {.ndv = 1500000, .min_value = 1.0, .max_value = 6000000.0});
    auto l_price = catalog.AddColumn(lineitem_id, "l_extendedprice", opt::DataType::kFloat64,
                                     {.ndv = 900000, .min_value = 900.0, .max_value = 105000.0});
    auto sum_price = catalog.AddColumn(lineitem_id, "sum_price", opt::DataType::kFloat64);

    opt::PlanBuilder builder(catalog);
    auto join = builder.Join(
        builder.Scan(orders_id), builder.Scan(lineitem_id),
        opt::ScalarExpr::MakeEq(opt::ScalarExpr::MakeCol(o_orderkey),
                                opt::ScalarExpr::MakeCol(l_orderkey)));
    auto agg = builder.Aggregate(
        join, {o_custkey},
        {opt::AggExpr{opt::AggFuncType::kSum, l_price, sum_price}});

    opt::Optimizer optimizer(catalog);
    auto result = optimizer.Optimize(agg);

    ASSERT_NE(result.best_plan, nullptr);
    EXPECT_GT(result.total_cost, 0.0);

    std::string formatted = vec::catalog::FormatPhysicalPlan(result.best_plan, &catalog);
    EXPECT_FALSE(formatted.empty());

    std::cout << "[SmokeTest] Optimized Physical Plan (Join->Aggregate):\n"
              << formatted << std::endl;
}
