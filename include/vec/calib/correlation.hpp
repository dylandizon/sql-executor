#pragma once

#include <string>
#include <vector>

#include "vec/calib/calibrator.hpp"
#include "vec/calib/cost_fitter.hpp"

namespace vec::calib {

struct PlanLatencyPoint {
    std::string label;
    double measured_ns{0.0};
    double default_cost{0.0};
    double calibrated_cost{0.0};
};

struct CorrelationReport {
    CostWeights calibrated_weights;
    FitResult fit_result;
    double default_spearman{0.0};
    double calibrated_spearman{0.0};
    std::vector<PlanLatencyPoint> points;
};

/// Computes Spearman rank correlation coefficient in [-1.0, 1.0] (with average-rank tie handling).
double SpearmanRankCorrelation(const std::vector<double>& a, const std::vector<double>& b);

/// Trains `CostWeights` on `train_cfg`, evaluates on `eval_cfg`, and compares
/// default vs. calibrated cost-ranking correlation against measured latency.
CorrelationReport EvaluateCostCorrelation(const CalibrationConfig& train_cfg = {},
                                          const CalibrationConfig& eval_cfg = {});

/// Formats `CorrelationReport` into a human-readable ASCII/Markdown summary.
std::string FormatCorrelationReport(const CorrelationReport& report);

}  // namespace vec::calib
