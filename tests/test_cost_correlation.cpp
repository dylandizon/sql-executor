#include <gtest/gtest.h>

#include <sstream>
#include <string>
#include <vector>

#include "vec/calib/calibrator.hpp"
#include "vec/calib/correlation.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/cli/cli_runner.hpp"

namespace {

using namespace vec::calib;

TEST(CostCorrelationTest, SpearmanRankCorrelationExact) {
    EXPECT_NEAR(SpearmanRankCorrelation({1.0, 2.0, 3.0, 4.0}, {10.0, 20.0, 30.0, 40.0}), 1.0,
                1e-9);
    EXPECT_NEAR(SpearmanRankCorrelation({1.0, 2.0, 3.0, 4.0}, {40.0, 30.0, 20.0, 10.0}), -1.0,
                1e-9);
    EXPECT_NEAR(SpearmanRankCorrelation({1.0, 2.0, 2.0, 4.0}, {10.0, 20.0, 20.0, 40.0}), 1.0,
                1e-9);
}

TEST(CostCorrelationTest, CalibratedSpearmanImprovesOverDefault) {
    CalibrationConfig train_cfg;
    train_cfg.cardinalities = {500, 2000};
    train_cfg.selectivities = {0.1, 0.5, 0.9};
    train_cfg.nlj_max_rows = 400;
    train_cfg.warmup_runs = 1;
    train_cfg.measure_runs = 3;

    CalibrationConfig eval_cfg;
    eval_cfg.cardinalities = {1000, 4000};
    eval_cfg.selectivities = {0.2, 0.8};
    eval_cfg.nlj_max_rows = 500;
    eval_cfg.warmup_runs = 1;
    eval_cfg.measure_runs = 3;

    const auto report = EvaluateCostCorrelation(train_cfg, eval_cfg);
    EXPECT_GT(report.calibrated_spearman, report.default_spearman + 0.20);
    EXPECT_GT(report.fit_result.r_squared, 0.90);

    const std::string formatted = FormatCorrelationReport(report);
    EXPECT_NE(formatted.find("Default Spearman"), std::string::npos);
    EXPECT_NE(formatted.find("Calibrated Spearman"), std::string::npos);
}

TEST(CostCorrelationTest, CliCalibrateReportCommand) {
    vec::catalog::Catalog cat;
    vec::cli::CliRunner runner(cat);

    std::ostringstream out;
    ASSERT_TRUE(runner.HandleLine(".calibrate_report", out));
    EXPECT_NE(out.str().find("Default Spearman"), std::string::npos);
    EXPECT_NE(out.str().find("Calibrated Spearman"), std::string::npos);
}

}  // namespace
