#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "vec/expr/simd_ops.hpp"

namespace vec::exec {

struct OperatorMetrics {
    std::string operator_name;
    int depth{0};
    double estimated_rows{0.0};
    double estimated_cost{0.0};
    expr::SimdBackend simd_backend{expr::ActiveBackend()};

    std::atomic<uint64_t> actual_rows{0};
    std::atomic<uint64_t> wall_time_ns{0};
    std::atomic<uint64_t> morsels_processed{0};
    std::atomic<uint64_t> row_groups_skipped{0};
    bool is_scan{false};
};

struct PlanProfile {
    std::vector<std::shared_ptr<OperatorMetrics>> nodes;
    uint64_t total_wall_time_ns{0};
};

inline std::string FormatExplainAnalyze(const PlanProfile& profile) {
    std::ostringstream out;
    out << "== EXPLAIN ANALYZE ==\n";
    out << "Total Execution Time: " << std::fixed << std::setprecision(3)
        << (static_cast<double>(profile.total_wall_time_ns) / 1e6) << " ms\n";

    for (const auto& m : profile.nodes) {
        out << std::string(static_cast<size_t>(m->depth) * 2, ' ') << m->operator_name
            << " [est_rows=" << std::fixed << std::setprecision(1) << m->estimated_rows
            << ", actual_rows=" << m->actual_rows.load(std::memory_order_relaxed)
            << ", time=" << std::setprecision(3)
            << (static_cast<double>(m->wall_time_ns.load(std::memory_order_relaxed)) / 1e6)
            << " ms, path=" << expr::BackendName(m->simd_backend);
        if (m->is_scan) {
            out << ", morsels=" << m->morsels_processed.load(std::memory_order_relaxed)
                << ", rg_skipped=" << m->row_groups_skipped.load(std::memory_order_relaxed);
        }
        out << "]\n";
    }
    return out.str();
}

}  // namespace vec::exec
