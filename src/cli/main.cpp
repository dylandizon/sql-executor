#include <iostream>

#include "opt/catalog/catalog.hpp"
#include "opt/ir/plan_builder.hpp"
#include "opt/optimizer/optimizer.hpp"
#include "vec/catalog/catalog_bridge.hpp"

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--smoke") {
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
        std::cout << vec::catalog::FormatPhysicalPlan(result.best_plan, &catalog);
        return 0;
    }

    std::cout << "vec-sql 0.1.0 (Vectorized C++20 SQL Query Execution Engine)\n";
    return 0;
}
