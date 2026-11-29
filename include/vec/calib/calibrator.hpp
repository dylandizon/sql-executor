#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vec::calib {

struct CalibrationSample {
    std::string op_name;
    size_t input_rows{0};
    size_t right_rows{0};
    size_t output_rows{0};
    double selectivity{1.0};
    uint64_t wall_time_ns{0};
};

struct CalibrationConfig {
    std::vector<size_t> cardinalities{1000, 5000, 20000};
    std::vector<double> selectivities{0.1, 0.5, 0.9};
    size_t nlj_max_rows{500};
    size_t warmup_runs{1};
    size_t measure_runs{3};
};

/// Runs isolated microbenchmarks for all 9 costed physical operators:
/// SeqScan, IndexScan, Filter, HashJoin, SortMergeJoin, NestedLoopJoin,
/// Sort, HashAggregate, and StreamAggregate.
std::vector<CalibrationSample> RunCalibrationSweep(const CalibrationConfig& cfg = {});

/// Formats calibration samples into an aligned ASCII table.
std::string FormatCalibrationTable(const std::vector<CalibrationSample>& samples);

}  // namespace vec::calib
