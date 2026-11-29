#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include "opt/catalog/catalog.hpp"
#include "opt/ir/plan_builder.hpp"
#include "opt/optimizer/optimizer.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/catalog/catalog_bridge.hpp"
#include "vec/sql/engine.hpp"
#include "vec/storage/loader.hpp"

namespace {

std::string Trim(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}

void PrintHelp() {
    std::cout << "Commands:\n"
              << "  .load <dir>      Load TPC-H .tbl files from directory\n"
              << "  .analyze         Compute statistics and sync optimizer catalog\n"
              << "  .explain <sql>   Print logical and physical plans\n"
              << "  .threads <N>     Set worker thread count (0 = hardware_concurrency)\n"
              << "  .tables          List registered tables and row counts\n"
              << "  .help            Show this help message\n"
              << "  .quit / .exit    Exit CLI\n"
              << "  <sql>;           Execute SQL query\n";
}

}  // namespace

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

    vec::catalog::Catalog catalog;
    vec::sql::QueryEngine engine(catalog);

    auto handle_line = [&](const std::string& raw) -> bool {
        std::string line = Trim(raw);
        if (line.empty()) return true;
        if (line == ".quit" || line == ".exit") return false;
        if (line == ".help") {
            PrintHelp();
            return true;
        }
        if (line.rfind(".load ", 0) == 0) {
            std::string dir = Trim(line.substr(6));
            auto tables = vec::storage::LoadTpchDirectory(dir);
            for (auto& [name, tbl] : tables) {
                if (!catalog.FindTable(name).has_value()) {
                    catalog.RegisterTable(tbl);
                    std::cout << "Loaded " << name << " (" << tbl->RowCount() << " rows)\n";
                }
            }
            return true;
        }
        if (line == ".analyze") {
            catalog.AnalyzeAll();
            std::cout << "Analyzed " << catalog.TableCount() << " table(s).\n";
            return true;
        }
        if (line.rfind(".threads ", 0) == 0) {
            size_t n = static_cast<size_t>(std::stoull(Trim(line.substr(9))));
            engine.SetNumThreads(n);
            std::cout << "Thread count set to " << engine.NumThreads() << ".\n";
            return true;
        }
        if (line == ".tables") {
            for (uint32_t i = 0; i < catalog.TableCount(); ++i) {
                const auto& te = catalog.GetTable(vec::catalog::TableHandle{i});
                std::cout << te.table->Name() << " (" << te.table->RowCount() << " rows)\n";
            }
            return true;
        }
        if (line.rfind(".explain ", 0) == 0) {
            std::cout << engine.ExplainSql(line.substr(9));
            return true;
        }

        auto res = engine.ExecuteSql(line);
        std::cout << vec::sql::QueryEngine::FormatResult(res);
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--load" && i + 1 < argc) {
            try {
                handle_line(std::string(".load ") + argv[++i]);
                catalog.AnalyzeAll();
            } catch (const std::exception& ex) {
                std::cerr << "Error: " << ex.what() << "\n";
                return 1;
            }
        } else if (arg == "-c" && i + 1 < argc) {
            try {
                handle_line(argv[++i]);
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
            if (!handle_line(line)) break;
        } catch (const std::exception& ex) {
            std::cerr << "Error: " << ex.what() << "\n";
        }
        std::cout << "vec-sql> " << std::flush;
    }
    return 0;
}
