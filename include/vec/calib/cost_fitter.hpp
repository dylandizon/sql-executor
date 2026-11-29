#pragma once

#include <string>
#include <vector>

#include "vec/calib/calibrator.hpp"

namespace vec::calib {

/// Mirrors the 11 cost parameters used by `opt::CostModel::EstimateLocalCost`.
struct CostWeights {
    double seq_io_cost_per_row{1.0};
    double random_io_cost_per_row{1.05};
    double index_lookup_overhead{5.0};
    double cpu_tuple_cost{0.01};
    double cpu_filter_cost{0.02};
    double cpu_project_cost{0.005};
    double hash_build_cost_per_row{0.15};
    double hash_probe_cost_per_row{0.05};
    double nlj_cost_per_pair{0.02};
    double merge_cost_per_row{0.04};
    double sort_cost_per_cmp{0.05};

    static constexpr CostWeights Defaults() noexcept { return CostWeights{}; }

    bool operator==(const CostWeights&) const noexcept = default;
};

struct FitResult {
    CostWeights weights;
    double r_squared{0.0};
    double mean_relative_error{0.0};
    size_t sample_count{0};
};

/// Fits `CostWeights` from isolated operator calibration samples using least-squares regression.
FitResult FitCostWeights(const std::vector<CalibrationSample>& samples);

/// Evaluates the local cost formula for a single calibration sample under `weights`.
double PredictSampleCost(const CalibrationSample& sample, const CostWeights& weights);

/// Serializes `CostWeights` (and optional fit metrics) to a JSON string.
std::string SerializeCostWeightsJson(const CostWeights& weights,
                                     const FitResult* fit = nullptr);

/// Deserializes `CostWeights` from a JSON string.
CostWeights DeserializeCostWeightsJson(const std::string& json_str);

}  // namespace vec::calib
