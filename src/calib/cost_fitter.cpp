#include "vec/calib/cost_fitter.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

namespace vec::calib {

namespace {

constexpr double kMinWeight = 1e-4;

/// Ordinary least squares through origin: y ≈ slope * x
double FitSlopeThroughOrigin(const std::vector<std::pair<double, double>>& pts,
                             double fallback) {
    double num = 0.0;
    double den = 0.0;
    for (const auto& [x, y] : pts) {
        if (x <= 0.0) continue;
        num += x * y;
        den += x * x;
    }
    if (den <= 0.0) return fallback;
    return std::max(kMinWeight, num / den);
}

/// Ordinary least squares with intercept: y ≈ intercept + slope * x
std::pair<double, double> FitLinearIntercept(const std::vector<std::pair<double, double>>& pts,
                                             double fallback_intercept,
                                             double fallback_slope) {
    if (pts.size() < 2) {
        return {fallback_intercept, FitSlopeThroughOrigin(pts, fallback_slope)};
    }
    double sum_x = 0.0;
    double sum_y = 0.0;
    for (const auto& [x, y] : pts) {
        sum_x += x;
        sum_y += y;
    }
    const double n = static_cast<double>(pts.size());
    const double mean_x = sum_x / n;
    const double mean_y = sum_y / n;

    double sxx = 0.0;
    double sxy = 0.0;
    for (const auto& [x, y] : pts) {
        const double dx = x - mean_x;
        const double dy = y - mean_y;
        sxx += dx * dx;
        sxy += dx * dy;
    }
    if (sxx <= 1e-12) {
        return {fallback_intercept, FitSlopeThroughOrigin(pts, fallback_slope)};
    }
    const double slope = std::max(kMinWeight, sxy / sxx);
    const double intercept = std::max(kMinWeight, mean_y - slope * mean_x);
    return {intercept, slope};
}

}  // namespace

double PredictSampleCost(const CalibrationSample& sample, const CostWeights& w) {
    const double in_r = std::max(1.0, static_cast<double>(sample.input_rows));
    const double right_r = std::max(1.0, static_cast<double>(sample.right_rows));
    const double out_r = std::max(1.0, static_cast<double>(sample.output_rows));

    if (sample.op_name == "SeqScan") {
        return in_r * (w.seq_io_cost_per_row + w.cpu_tuple_cost);
    }
    if (sample.op_name == "IndexScan") {
        const double fetched = std::max(1.0, in_r * sample.selectivity);
        return w.index_lookup_overhead + fetched * (w.random_io_cost_per_row + w.cpu_tuple_cost);
    }
    if (sample.op_name == "Filter") {
        return in_r * w.cpu_filter_cost;
    }
    if (sample.op_name == "Project") {
        return in_r * w.cpu_project_cost;
    }
    if (sample.op_name == "HashJoin") {
        return right_r * w.hash_build_cost_per_row + in_r * w.hash_probe_cost_per_row +
               out_r * w.cpu_tuple_cost;
    }
    if (sample.op_name == "SortMergeJoin") {
        return (in_r + right_r) * w.merge_cost_per_row + out_r * w.cpu_tuple_cost;
    }
    if (sample.op_name == "NestedLoopJoin") {
        return in_r * right_r * w.nlj_cost_per_pair + out_r * w.cpu_tuple_cost;
    }
    if (sample.op_name == "HashAggregate") {
        return in_r * w.hash_build_cost_per_row + out_r * w.cpu_tuple_cost;
    }
    if (sample.op_name == "StreamAggregate") {
        return in_r * w.cpu_tuple_cost;
    }
    if (sample.op_name == "Sort") {
        const double n = std::max(2.0, in_r);
        return in_r * std::log2(n) * w.sort_cost_per_cmp;
    }
    throw std::invalid_argument("Unknown operator in calibration sample: " + sample.op_name);
}

FitResult FitCostWeights(const std::vector<CalibrationSample>& samples) {
    CostWeights w = CostWeights::Defaults();

    std::vector<std::pair<double, double>> seq_pts;
    std::vector<std::pair<double, double>> idx_pts;
    std::vector<std::pair<double, double>> flt_pts;
    std::vector<std::pair<double, double>> hj_pts;
    std::vector<std::pair<double, double>> smj_pts;
    std::vector<std::pair<double, double>> nlj_pts;
    std::vector<std::pair<double, double>> hagg_pts;
    std::vector<std::pair<double, double>> sagg_pts;
    std::vector<std::pair<double, double>> sort_pts;

    for (const auto& s : samples) {
        const double y = static_cast<double>(s.wall_time_ns);
        const double in_r = std::max(1.0, static_cast<double>(s.input_rows));
        const double right_r = std::max(1.0, static_cast<double>(s.right_rows));
        const double out_r = std::max(1.0, static_cast<double>(s.output_rows));

        if (s.op_name == "StreamAggregate") {
            sagg_pts.emplace_back(in_r, y);
        } else if (s.op_name == "SeqScan") {
            seq_pts.emplace_back(in_r, y);
        } else if (s.op_name == "IndexScan") {
            idx_pts.emplace_back(std::max(1.0, in_r * s.selectivity), y);
        } else if (s.op_name == "Filter") {
            flt_pts.emplace_back(in_r, y);
        } else if (s.op_name == "HashAggregate") {
            hagg_pts.emplace_back(in_r, y);
        } else if (s.op_name == "HashJoin") {
            hj_pts.emplace_back(in_r, y);
        } else if (s.op_name == "SortMergeJoin") {
            smj_pts.emplace_back(in_r + right_r, y - out_r * 0.0);  // adjusted after cpu_tuple fit
        } else if (s.op_name == "NestedLoopJoin") {
            nlj_pts.emplace_back(in_r * right_r, y);
        } else if (s.op_name == "Sort") {
            const double n = std::max(2.0, in_r);
            sort_pts.emplace_back(in_r * std::log2(n), y);
        }
    }

    // 1. cpu_tuple_cost & seq_io_cost_per_row from SeqScan + StreamAggregate:
    // Cap cpu_tuple_cost to at most 25% of SeqScan's per-row cost when SeqScan samples exist,
    // so StreamAggregate/Sort overhead cannot inflate SeqScan/IndexScan predictions.
    const double sagg_slope = FitSlopeThroughOrigin(sagg_pts, w.cpu_tuple_cost);
    const double seq_total =
        FitSlopeThroughOrigin(seq_pts, w.seq_io_cost_per_row + w.cpu_tuple_cost);
    w.cpu_tuple_cost = seq_pts.empty() ? sagg_slope : std::min(sagg_slope, 0.25 * seq_total);
    w.cpu_tuple_cost = std::max(kMinWeight, w.cpu_tuple_cost);
    w.cpu_project_cost = std::max(kMinWeight, 0.5 * w.cpu_tuple_cost);

    // 2. seq_io_cost_per_row from SeqScan: y ≈ in_r * (seq_io + cpu_tuple)
    w.seq_io_cost_per_row = std::max(kMinWeight, seq_total - w.cpu_tuple_cost);

    // 3. index_lookup_overhead & random_io_cost_per_row from IndexScan
    auto [idx_overhead, idx_per_row] = FitLinearIntercept(
        idx_pts, w.index_lookup_overhead, w.random_io_cost_per_row + w.cpu_tuple_cost);
    w.index_lookup_overhead = idx_overhead;
    w.random_io_cost_per_row = std::max(kMinWeight, idx_per_row - w.cpu_tuple_cost);

    // 4. cpu_filter_cost from Filter
    w.cpu_filter_cost = FitSlopeThroughOrigin(flt_pts, w.cpu_filter_cost);

    // 5. hash_build_cost_per_row from HashAggregate (subtracting out_rows * cpu_tuple_cost)
    std::vector<std::pair<double, double>> hagg_adj;
    hagg_adj.reserve(hagg_pts.size());
    size_t hagg_i = 0;
    for (const auto& s : samples) {
        if (s.op_name == "HashAggregate") {
            const double y = static_cast<double>(s.wall_time_ns);
            const double out_r = std::max(1.0, static_cast<double>(s.output_rows));
            hagg_adj.emplace_back(hagg_pts[hagg_i].first, std::max(0.0, y - out_r * w.cpu_tuple_cost));
            ++hagg_i;
        }
    }
    w.hash_build_cost_per_row = FitSlopeThroughOrigin(hagg_adj, w.hash_build_cost_per_row);

    // 6. hash_probe_cost_per_row from HashJoin (subtracting right * build + out * cpu_tuple)
    std::vector<std::pair<double, double>> hj_adj;
    hj_adj.reserve(hj_pts.size());
    for (const auto& s : samples) {
        if (s.op_name == "HashJoin") {
            const double y = static_cast<double>(s.wall_time_ns);
            const double in_r = std::max(1.0, static_cast<double>(s.input_rows));
            const double right_r = std::max(1.0, static_cast<double>(s.right_rows));
            const double out_r = std::max(1.0, static_cast<double>(s.output_rows));
            const double rem =
                std::max(0.0, y - right_r * w.hash_build_cost_per_row - out_r * w.cpu_tuple_cost);
            hj_adj.emplace_back(in_r, rem);
        }
    }
    w.hash_probe_cost_per_row = FitSlopeThroughOrigin(hj_adj, w.hash_probe_cost_per_row);

    // 7. merge_cost_per_row from SortMergeJoin
    std::vector<std::pair<double, double>> smj_adj;
    smj_adj.reserve(smj_pts.size());
    for (const auto& s : samples) {
        if (s.op_name == "SortMergeJoin") {
            const double y = static_cast<double>(s.wall_time_ns);
            const double in_r = std::max(1.0, static_cast<double>(s.input_rows));
            const double right_r = std::max(1.0, static_cast<double>(s.right_rows));
            const double out_r = std::max(1.0, static_cast<double>(s.output_rows));
            smj_adj.emplace_back(in_r + right_r, std::max(0.0, y - out_r * w.cpu_tuple_cost));
        }
    }
    w.merge_cost_per_row = FitSlopeThroughOrigin(smj_adj, w.merge_cost_per_row);

    // 8. nlj_cost_per_pair from NestedLoopJoin
    std::vector<std::pair<double, double>> nlj_adj;
    nlj_adj.reserve(nlj_pts.size());
    for (const auto& s : samples) {
        if (s.op_name == "NestedLoopJoin") {
            const double y = static_cast<double>(s.wall_time_ns);
            const double in_r = std::max(1.0, static_cast<double>(s.input_rows));
            const double right_r = std::max(1.0, static_cast<double>(s.right_rows));
            const double out_r = std::max(1.0, static_cast<double>(s.output_rows));
            nlj_adj.emplace_back(in_r * right_r, std::max(0.0, y - out_r * w.cpu_tuple_cost));
        }
    }
    w.nlj_cost_per_pair = FitSlopeThroughOrigin(nlj_adj, w.nlj_cost_per_pair);

    // 9. sort_cost_per_cmp from Sort
    w.sort_cost_per_cmp = FitSlopeThroughOrigin(sort_pts, w.sort_cost_per_cmp);

    // Compute overall R^2 and mean relative error across samples
    FitResult res;
    res.weights = w;
    res.sample_count = samples.size();
    if (!samples.empty()) {
        double mean_y = 0.0;
        for (const auto& s : samples) {
            mean_y += static_cast<double>(s.wall_time_ns);
        }
        mean_y /= static_cast<double>(samples.size());

        double ss_res = 0.0;
        double ss_tot = 0.0;
        double sum_rel_err = 0.0;
        for (const auto& s : samples) {
            const double actual = static_cast<double>(s.wall_time_ns);
            const double pred = PredictSampleCost(s, w);
            const double err = actual - pred;
            ss_res += err * err;
            const double dev = actual - mean_y;
            ss_tot += dev * dev;
            if (actual > 0.0) {
                sum_rel_err += std::abs(err) / actual;
            }
        }
        res.r_squared = (ss_tot > 0.0) ? (1.0 - ss_res / ss_tot) : 1.0;
        res.mean_relative_error = sum_rel_err / static_cast<double>(samples.size());
    }

    return res;
}

std::string SerializeCostWeightsJson(const CostWeights& w, const FitResult* fit) {
    nlohmann::json j;
    j["version"] = 1;
    j["weights"] = {
        {"seq_io_cost_per_row", w.seq_io_cost_per_row},
        {"random_io_cost_per_row", w.random_io_cost_per_row},
        {"index_lookup_overhead", w.index_lookup_overhead},
        {"cpu_tuple_cost", w.cpu_tuple_cost},
        {"cpu_filter_cost", w.cpu_filter_cost},
        {"cpu_project_cost", w.cpu_project_cost},
        {"hash_build_cost_per_row", w.hash_build_cost_per_row},
        {"hash_probe_cost_per_row", w.hash_probe_cost_per_row},
        {"nlj_cost_per_pair", w.nlj_cost_per_pair},
        {"merge_cost_per_row", w.merge_cost_per_row},
        {"sort_cost_per_cmp", w.sort_cost_per_cmp},
    };
    if (fit != nullptr) {
        j["fit_metrics"] = {
            {"r_squared", fit->r_squared},
            {"mean_relative_error", fit->mean_relative_error},
            {"sample_count", fit->sample_count},
        };
    }
    return j.dump(2);
}

CostWeights DeserializeCostWeightsJson(const std::string& json_str) {
    const auto j = nlohmann::json::parse(json_str);
    if (!j.contains("weights") || !j["weights"].is_object()) {
        throw std::invalid_argument("Invalid cost config JSON: missing 'weights' object");
    }
    const auto& wj = j["weights"];
    CostWeights w;
    w.seq_io_cost_per_row = wj.at("seq_io_cost_per_row").get<double>();
    w.random_io_cost_per_row = wj.at("random_io_cost_per_row").get<double>();
    w.index_lookup_overhead = wj.at("index_lookup_overhead").get<double>();
    w.cpu_tuple_cost = wj.at("cpu_tuple_cost").get<double>();
    w.cpu_filter_cost = wj.at("cpu_filter_cost").get<double>();
    w.cpu_project_cost = wj.at("cpu_project_cost").get<double>();
    w.hash_build_cost_per_row = wj.at("hash_build_cost_per_row").get<double>();
    w.hash_probe_cost_per_row = wj.at("hash_probe_cost_per_row").get<double>();
    w.nlj_cost_per_pair = wj.at("nlj_cost_per_pair").get<double>();
    w.merge_cost_per_row = wj.at("merge_cost_per_row").get<double>();
    w.sort_cost_per_cmp = wj.at("sort_cost_per_cmp").get<double>();
    return w;
}

}  // namespace vec::calib
