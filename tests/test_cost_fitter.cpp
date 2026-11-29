#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

#include "vec/calib/calibrator.hpp"
#include "vec/calib/cost_fitter.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/cli/cli_runner.hpp"

namespace {

using namespace vec::calib;

TEST(CostFitterTest, SyntheticExactLinearRecovery) {
    CostWeights truth;
    truth.seq_io_cost_per_row = 2.5;
    truth.random_io_cost_per_row = 3.2;
    truth.index_lookup_overhead = 150.0;
    truth.cpu_tuple_cost = 0.8;
    truth.cpu_filter_cost = 1.4;
    truth.cpu_project_cost = 0.4;
    truth.hash_build_cost_per_row = 45.0;
    truth.hash_probe_cost_per_row = 18.0;
    truth.nlj_cost_per_pair = 120.0;
    truth.merge_cost_per_row = 22.0;
    truth.sort_cost_per_cmp = 11.0;

    std::vector<CalibrationSample> samples;
    for (size_t n : {500u, 2000u, 8000u}) {
        auto add = [&](const std::string& op, size_t r_rows, size_t out_r, double sel) {
            CalibrationSample s{op, n, r_rows, out_r, sel, 0};
            s.wall_time_ns = static_cast<uint64_t>(std::llround(PredictSampleCost(s, truth)));
            samples.push_back(s);
        };
        add("StreamAggregate", 0, 16, 1.0);
        add("SeqScan", 0, n, 1.0);
        for (double sel : {0.1, 0.5, 0.9}) {
            const size_t out_r = static_cast<size_t>(static_cast<double>(n) * sel);
            add("IndexScan", 0, out_r, sel);
            add("Filter", 0, out_r, sel);
        }
        add("HashAggregate", 0, 16, 1.0);
        add("HashJoin", n, n, 1.0);
        add("SortMergeJoin", n, n, 1.0);
        add("Sort", 0, n, 1.0);
    }
    for (size_t n : {100u, 300u}) {
        CalibrationSample s{"NestedLoopJoin", n, n, n, 1.0, 0};
        s.wall_time_ns = static_cast<uint64_t>(std::llround(PredictSampleCost(s, truth)));
        samples.push_back(s);
    }

    const FitResult fit = FitCostWeights(samples);
    EXPECT_GT(fit.r_squared, 0.9999);
    EXPECT_LT(fit.mean_relative_error, 0.01);

    EXPECT_NEAR(fit.weights.cpu_tuple_cost, truth.cpu_tuple_cost, 1e-2);
    EXPECT_NEAR(fit.weights.seq_io_cost_per_row, truth.seq_io_cost_per_row, 1e-2);
    EXPECT_NEAR(fit.weights.random_io_cost_per_row, truth.random_io_cost_per_row, 1e-2);
    EXPECT_NEAR(fit.weights.index_lookup_overhead, truth.index_lookup_overhead, 2.0);
    EXPECT_NEAR(fit.weights.cpu_filter_cost, truth.cpu_filter_cost, 1e-2);
    EXPECT_NEAR(fit.weights.hash_build_cost_per_row, truth.hash_build_cost_per_row, 0.1);
    EXPECT_NEAR(fit.weights.hash_probe_cost_per_row, truth.hash_probe_cost_per_row, 0.1);
    EXPECT_NEAR(fit.weights.nlj_cost_per_pair, truth.nlj_cost_per_pair, 0.1);
    EXPECT_NEAR(fit.weights.merge_cost_per_row, truth.merge_cost_per_row, 0.1);
    EXPECT_NEAR(fit.weights.sort_cost_per_cmp, truth.sort_cost_per_cmp, 0.1);
}

TEST(CostFitterTest, LiveCalibrationSweepAndJsonRoundTrip) {
    CalibrationConfig cfg;
    cfg.cardinalities = {300, 900};
    cfg.selectivities = {0.2, 0.8};
    cfg.nlj_max_rows = 300;
    cfg.warmup_runs = 0;
    cfg.measure_runs = 1;

    const auto samples = RunCalibrationSweep(cfg);
    const auto fit = FitCostWeights(samples);

    EXPECT_EQ(fit.sample_count, samples.size());
    EXPECT_GT(fit.weights.seq_io_cost_per_row, 0.0);
    EXPECT_GT(fit.weights.random_io_cost_per_row, 0.0);
    EXPECT_GT(fit.weights.index_lookup_overhead, 0.0);
    EXPECT_GT(fit.weights.cpu_tuple_cost, 0.0);
    EXPECT_GT(fit.weights.cpu_filter_cost, 0.0);
    EXPECT_GT(fit.weights.cpu_project_cost, 0.0);
    EXPECT_GT(fit.weights.hash_build_cost_per_row, 0.0);
    EXPECT_GT(fit.weights.hash_probe_cost_per_row, 0.0);
    EXPECT_GT(fit.weights.nlj_cost_per_pair, 0.0);
    EXPECT_GT(fit.weights.merge_cost_per_row, 0.0);
    EXPECT_GT(fit.weights.sort_cost_per_cmp, 0.0);

    const std::string json_str = SerializeCostWeightsJson(fit.weights, &fit);
    const auto parsed = nlohmann::json::parse(json_str);
    EXPECT_TRUE(parsed.contains("weights"));
    EXPECT_TRUE(parsed.contains("fit_metrics"));

    const CostWeights round_tripped = DeserializeCostWeightsJson(json_str);
    EXPECT_EQ(round_tripped, fit.weights);
}

TEST(CostFitterTest, CliCalibrateFitWritesJsonFile) {
    vec::catalog::Catalog cat;
    vec::cli::CliRunner runner(cat);

    const auto tmp_path =
        std::filesystem::temp_directory_path() / "vec_sql_test_cost_weights.json";
    std::filesystem::remove(tmp_path);

    std::ostringstream out;
    ASSERT_TRUE(runner.HandleLine(".calibrate_fit \"" + tmp_path.string() + "\"", out));
    EXPECT_NE(out.str().find("Wrote calibrated CostModel JSON"), std::string::npos);
    ASSERT_TRUE(std::filesystem::exists(tmp_path));

    std::ifstream ifs(tmp_path);
    std::ostringstream buf;
    buf << ifs.rdbuf();
    const CostWeights loaded = DeserializeCostWeightsJson(buf.str());
    EXPECT_GT(loaded.seq_io_cost_per_row, 0.0);
    EXPECT_GT(loaded.nlj_cost_per_pair, 0.0);

    std::filesystem::remove(tmp_path);
}

}  // namespace
