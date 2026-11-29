#include <gtest/gtest.h>

#include <set>
#include <sstream>
#include <string>

#include "vec/calib/calibrator.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/cli/cli_runner.hpp"

namespace {

TEST(CalibrationTest, All9OperatorsSweepProducesStructuredSamples) {
    vec::calib::CalibrationConfig cfg;
    cfg.cardinalities = {200, 600};
    cfg.selectivities = {0.2, 0.8};
    cfg.nlj_max_rows = 400;
    cfg.warmup_runs = 0;
    cfg.measure_runs = 1;

    const auto samples = vec::calib::RunCalibrationSweep(cfg);
    // Per cardinality: 1 SeqScan + 2 IndexScan + 2 Filter + 1 HJ + 1 SMJ + 1 NLJ + 1 Sort + 1 HashAgg + 1 StreamAgg = 11
    EXPECT_EQ(samples.size(), 22u);

    std::set<std::string> seen_ops;
    for (const auto& s : samples) {
        seen_ops.insert(s.op_name);
        EXPECT_GT(s.input_rows, 0u);
        EXPECT_GT(s.wall_time_ns, 0u);
        EXPECT_GE(s.selectivity, 0.0);
        EXPECT_LE(s.selectivity, 1.0);
    }

    for (const char* expected :
         {"SeqScan", "IndexScan", "Filter", "HashJoin", "SortMergeJoin",
          "NestedLoopJoin", "Sort", "HashAggregate", "StreamAggregate"}) {
        EXPECT_TRUE(seen_ops.contains(expected)) << "Missing operator: " << expected;
    }

    const std::string table = vec::calib::FormatCalibrationTable(samples);
    EXPECT_NE(table.find("Total samples: 22"), std::string::npos);
    EXPECT_NE(table.find("StreamAggregate"), std::string::npos);
}

TEST(CalibrationTest, CliDotCalibrateCommand) {
    vec::catalog::Catalog cat;
    vec::cli::CliRunner runner(cat);

    std::ostringstream out;
    ASSERT_TRUE(runner.HandleLine(".calibrate", out));
    const std::string table = out.str();
    for (const char* expected :
         {"SeqScan", "IndexScan", "Filter", "HashJoin", "SortMergeJoin",
          "NestedLoopJoin", "Sort", "HashAggregate", "StreamAggregate"}) {
        EXPECT_NE(table.find(expected), std::string::npos) << "Missing in CLI output: " << expected;
    }
}

}  // namespace
