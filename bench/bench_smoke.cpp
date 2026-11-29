#include <benchmark/benchmark.h>

#include "opt/catalog/catalog.hpp"
#include "opt/ir/plan_builder.hpp"
#include "opt/optimizer/optimizer.hpp"

static void BM_LiboptOptimizeSimple(benchmark::State& state) {
    opt::Catalog catalog;
    auto tid = catalog.AddTable("lineitem", 6001215);
    auto col_qty = catalog.AddColumn(tid, "l_quantity", opt::DataType::kInt64,
                                     {.ndv = 50, .min_value = 1.0, .max_value = 50.0});
    auto col_price = catalog.AddColumn(tid, "l_extendedprice", opt::DataType::kFloat64,
                                       {.ndv = 900000, .min_value = 900.0, .max_value = 105000.0});

    opt::PlanBuilder builder(catalog);
    auto pred = opt::ScalarExpr::MakeComp(opt::CompOp::kLt, opt::ScalarExpr::MakeCol(col_qty),
                                          opt::ScalarExpr::MakeInt(24));
    auto plan = builder.Project(builder.Filter(builder.Scan(tid), pred), {col_qty, col_price});

    for (auto _ : state) {
        opt::Optimizer optimizer(catalog);
        auto res = optimizer.Optimize(plan);
        benchmark::DoNotOptimize(res);
    }
}

BENCHMARK(BM_LiboptOptimizeSimple);
