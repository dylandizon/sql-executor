#include <iostream>
#include <string>

#include "opt/catalog/catalog.hpp"
#include "opt/ir/plan_builder.hpp"
#include "opt/optimizer/optimizer.hpp"
#include "vec/calib/calibrator.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/catalog/catalog_bridge.hpp"
#include "vec/cli/cli_runner.hpp"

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

    if (argc > 1 && std::string(argv[1]) == "--calibrate") {
        auto samples = vec::calib::RunCalibrationSweep();
        std::cout << vec::calib::FormatCalibrationTable(samples);
        return 0;
    }

    vec::catalog::Catalog catalog;
    vec::cli::CliRunner runner(catalog);

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--load" && i + 1 < argc) {
            try {
                runner.HandleLine(std::string(".load ") + argv[++i], std::cout);
                catalog.AnalyzeAll();
            } catch (const std::exception& ex) {
                std::cerr << "Error: " << ex.what() << "\n";
                return 1;
            }
        } else if (arg == "--cost-config" && i + 1 < argc) {
            try {
                runner.Engine().LoadCostConfig(argv[++i]);
            } catch (const std::exception& ex) {
                std::cerr << "Error: " << ex.what() << "\n";
                return 1;
            }
        } else if (arg == "-c" && i + 1 < argc) {
            try {
                runner.HandleLine(argv[++i], std::cout);
            } catch (const std::exception& ex) {
                std::cerr << "Error: " << ex.what() << "\n";
                return 1;
            }
            return 0;
        }
    }

    std::cout << "vec-sql 0.1.0 (Vectorized C++20 SQL Query Execution Engine)\n"
              << "Type .help for commands.\n";

    std::string line;
    std::cout << "vec-sql> " << std::flush;
    while (std::getline(std::cin, line)) {
        try {
            if (!runner.HandleLine(line, std::cout)) break;
        } catch (const std::exception& ex) {
            std::cerr << "Error: " << ex.what() << "\n";
        }
        std::cout << "vec-sql> " << std::flush;
    }
    return 0;
}
