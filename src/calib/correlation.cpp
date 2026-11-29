#include "vec/calib/correlation.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <stdexcept>

namespace vec::calib {

namespace {

std::vector<double> ComputeAverageRanks(const std::vector<double>& vals) {
    const size_t n = vals.size();
    std::vector<size_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(),
              [&](size_t i, size_t j) { return vals[i] < vals[j]; });

    std::vector<double> ranks(n, 0.0);
    size_t i = 0;
    while (i < n) {
        size_t j = i + 1;
        while (j < n && vals[order[j]] == vals[order[i]]) {
            ++j;
        }
        const double avg_rank =
            0.5 * (static_cast<double>(i + 1) + static_cast<double>(j));
        for (size_t k = i; k < j; ++k) {
            ranks[order[k]] = avg_rank;
        }
        i = j;
    }
    return ranks;
}

std::string MakeSampleLabel(const CalibrationSample& s) {
    std::ostringstream oss;
    oss << s.op_name << "(N=" << s.input_rows;
    if (s.op_name == "IndexScan" || s.op_name == "Filter") {
        oss << ",sel=" << std::fixed << std::setprecision(2) << s.selectivity;
    }
    oss << ")";
    return oss.str();
}

}  // namespace

double SpearmanRankCorrelation(const std::vector<double>& a, const std::vector<double>& b) {
    if (a.size() != b.size()) {
        throw std::invalid_argument("SpearmanRankCorrelation: vectors must have equal length");
    }
    const size_t n = a.size();
    if (n < 2) return 1.0;

    const auto ra = ComputeAverageRanks(a);
    const auto rb = ComputeAverageRanks(b);

    const double mean_a = 0.5 * static_cast<double>(n + 1);
    const double mean_b = 0.5 * static_cast<double>(n + 1);

    double num = 0.0;
    double den_a = 0.0;
    double den_b = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double da = ra[i] - mean_a;
        const double db = rb[i] - mean_b;
        num += da * db;
        den_a += da * da;
        den_b += db * db;
    }
    const double denom = std::sqrt(den_a * den_b);
    if (denom <= 0.0) return 0.0;
    return num / denom;
}

CorrelationReport EvaluateCostCorrelation(const CalibrationConfig& train_cfg,
                                          const CalibrationConfig& eval_cfg) {
    const auto train_samples = RunCalibrationSweep(train_cfg);
    const FitResult fit = FitCostWeights(train_samples);

    const auto eval_samples = RunCalibrationSweep(eval_cfg);
    const CostWeights defaults = CostWeights::Defaults();

    CorrelationReport report;
    report.calibrated_weights = fit.weights;
    report.fit_result = fit;
    report.points.reserve(eval_samples.size());

    std::vector<double> measured;
    std::vector<double> def_costs;
    std::vector<double> cal_costs;
    measured.reserve(eval_samples.size());
    def_costs.reserve(eval_samples.size());
    cal_costs.reserve(eval_samples.size());

    for (const auto& s : eval_samples) {
        const double m = static_cast<double>(s.wall_time_ns);
        const double dc = PredictSampleCost(s, defaults);
        const double cc = PredictSampleCost(s, fit.weights);
        measured.push_back(m);
        def_costs.push_back(dc);
        cal_costs.push_back(cc);
        report.points.push_back(PlanLatencyPoint{
            .label = MakeSampleLabel(s),
            .measured_ns = m,
            .default_cost = dc,
            .calibrated_cost = cc,
        });
    }

    report.default_spearman = SpearmanRankCorrelation(measured, def_costs);
    report.calibrated_spearman = SpearmanRankCorrelation(measured, cal_costs);
    return report;
}

std::string FormatCorrelationReport(const CorrelationReport& report) {
    std::ostringstream oss;
    oss << "== Cost Model Calibration & Correlation Report ==\n";
    oss << "Samples evaluated : " << report.points.size() << "\n";
    oss << std::fixed << std::setprecision(4)
        << "Default Spearman  : " << report.default_spearman << "\n"
        << "Calibrated Spearman: " << report.calibrated_spearman << "\n"
        << "Improvement       : " << std::showpos
        << (report.calibrated_spearman - report.default_spearman) << std::noshowpos << "\n"
        << "Fit R^2           : " << report.fit_result.r_squared << "\n\n";

    oss << std::left << std::setw(28) << "Operator/Plan" << std::right << std::setw(14)
        << "Measured (ns)" << std::setw(15) << "Default Cost" << std::setw(17)
        << "Calibrated Cost\n";
    oss << std::string(74, '-') << "\n";
    for (const auto& pt : report.points) {
        oss << std::left << std::setw(28) << pt.label << std::right << std::setw(14)
            << std::fixed << std::setprecision(0) << pt.measured_ns << std::setw(15)
            << std::setprecision(2) << pt.default_cost << std::setw(17) << std::setprecision(1)
            << pt.calibrated_cost << "\n";
    }
    return oss.str();
}

}  // namespace vec::calib
