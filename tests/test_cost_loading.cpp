#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <sstream>
#include <string>

#include "opt/ir/plan_builder.hpp"
#include "vec/calib/calibrated_optimizer.hpp"
#include "vec/calib/cost_fitter.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/catalog/catalog_bridge.hpp"
#include "vec/cli/cli_runner.hpp"
#include "vec/sql/engine.hpp"
#include "vec/storage/table.hpp"
#include "vec/vector/types.hpp"

namespace {

using namespace vec::calib;
using namespace vec::catalog;
using namespace vec::cli;
using namespace vec::sql;
using namespace vec::storage;
using namespace vec::vector;

std::shared_ptr<Table> MakeIndexedTable(const std::string& name, size_t n_rows) {
    TableSchema schema;
    schema.table_name = name;
    schema.columns = {
        {"k", LogicalType::kInt64},
        {"v", LogicalType::kFloat64},
    };
    auto tbl = std::make_shared<Table>(schema);
    for (size_t i = 0; i < n_rows; ++i) {
        tbl->AppendRow({ScalarValue{static_cast<int64_t>(i)},
                        ScalarValue{static_cast<double>(i) * 1.5}});
    }
    return tbl;
}

TEST(CostLoadingTest, CalibratedWeightsChangeOptimizerPlanCostAndChoice) {
    Catalog cat;
    auto th = cat.RegisterTable(MakeIndexedTable("items", 1000));
    auto col_k = *cat.FindColumn(th, "k");
    auto col_v = *cat.FindColumn(th, "v");
    cat.RegisterIndex(th, "idx_items_k", {col_k});
    cat.AnalyzeAll();

    opt::PlanBuilder builder(cat.OptCatalog());
    auto scan = builder.Scan(cat.ToOptTableId(th));
    auto pred = opt::ScalarExpr::MakeComp(opt::CompOp::kLt,
                                          opt::ScalarExpr::MakeCol(cat.ToOptColumnId(col_k)),
                                          opt::ScalarExpr::MakeInt(200));
    auto flt = builder.Filter(scan, pred);
    auto proj = builder.Project(flt, {cat.ToOptColumnId(col_k), cat.ToOptColumnId(col_v)});

    // Default weights
    auto def_res = OptimizeWithWeights(cat.OptCatalog(), proj, opt::PropertySet::Empty(),
                                       std::nullopt);

    // Custom weights: make IndexScan very expensive so SeqScan + Filter wins
    CostWeights w_seq_wins = CostWeights::Defaults();
    w_seq_wins.seq_io_cost_per_row = 1.0;
    w_seq_wins.random_io_cost_per_row = 1000.0;
    w_seq_wins.index_lookup_overhead = 50000.0;
    auto seq_res = OptimizeWithWeights(cat.OptCatalog(), proj, opt::PropertySet::Empty(),
                                       w_seq_wins);
    const std::string seq_plan_str =
        vec::catalog::FormatPhysicalPlan(seq_res.best_plan, &cat.OptCatalog());
    EXPECT_NE(seq_plan_str.find("SeqScan"), std::string::npos);

    // Custom weights: make SeqScan very expensive so IndexScan wins
    CostWeights w_idx_wins = CostWeights::Defaults();
    w_idx_wins.seq_io_cost_per_row = 1000.0;
    w_idx_wins.random_io_cost_per_row = 1.0;
    w_idx_wins.index_lookup_overhead = 5.0;
    auto idx_res = OptimizeWithWeights(cat.OptCatalog(), proj, opt::PropertySet::Empty(),
                                       w_idx_wins);
    const std::string idx_plan_str =
        vec::catalog::FormatPhysicalPlan(idx_res.best_plan, &cat.OptCatalog());
    EXPECT_NE(idx_plan_str.find("IndexScan"), std::string::npos);
    EXPECT_NE(def_res.total_cost, idx_res.total_cost);
}

TEST(CostLoadingTest, QueryEngineAndCliLoadCostConfigEndToEnd) {
    Catalog cat;
    auto th = cat.RegisterTable(MakeIndexedTable("items", 500));
    auto col_k = *cat.FindColumn(th, "k");
    cat.RegisterIndex(th, "idx_items_k", {col_k});
    cat.AnalyzeAll();

    CliRunner runner(cat);
    const auto tmp_path =
        std::filesystem::temp_directory_path() / "vec_sql_test_loaded_cost.json";
    std::filesystem::remove(tmp_path);

    // 1. Calibrate & emit JSON
    std::ostringstream out_fit;
    ASSERT_TRUE(runner.HandleLine(".calibrate_fit \"" + tmp_path.string() + "\"", out_fit));
    ASSERT_TRUE(std::filesystem::exists(tmp_path));

    // 2. Load cost config into QueryEngine via CLI
    std::ostringstream out_load;
    ASSERT_TRUE(runner.HandleLine(".load_cost_config \"" + tmp_path.string() + "\"", out_load));
    EXPECT_NE(out_load.str().find("Loaded calibrated CostModel config"), std::string::npos);
    ASSERT_TRUE(runner.Engine().GetCostWeights().has_value());

    // 3. Execute SQL and ExplainSql using calibrated weights
    const std::string sql = "SELECT COUNT(*) AS cnt FROM items WHERE k < 50;";
    std::ostringstream out_explain;
    ASSERT_TRUE(runner.HandleLine(".explain " + sql, out_explain));
    EXPECT_NE(out_explain.str().find("Physical Plan"), std::string::npos);

    auto res = runner.Engine().ExecuteSql(sql);
    ASSERT_EQ(res.result.TotalRows(), 1u);
    EXPECT_EQ(std::get<int64_t>(res.result.GetValue(0, 0)), 50);

    std::filesystem::remove(tmp_path);
}

}  // namespace
