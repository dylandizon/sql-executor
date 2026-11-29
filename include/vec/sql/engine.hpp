#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "vec/calib/cost_fitter.hpp"
#include "vec/catalog/catalog.hpp"
#include "vec/exec/pipeline.hpp"

namespace vec::sql {

struct SqlExecutionResult {
    std::vector<std::string> column_names;
    exec::QueryResult result;
    std::string explain_text;
};

class QueryEngine {
public:
    explicit QueryEngine(const catalog::Catalog& catalog, size_t num_threads = 1)
        : catalog_(catalog), num_threads_(num_threads) {}

    void SetNumThreads(size_t num_threads) noexcept { num_threads_ = num_threads; }
    size_t NumThreads() const noexcept { return num_threads_; }

    void SetCostWeights(calib::CostWeights weights) noexcept { cost_weights_ = weights; }
    void ClearCostWeights() noexcept { cost_weights_.reset(); }
    void LoadCostConfig(const std::string& path);
    const std::optional<calib::CostWeights>& GetCostWeights() const noexcept {
        return cost_weights_;
    }

    SqlExecutionResult ExecuteSql(std::string_view sql) const;
    std::string ExplainSql(std::string_view sql) const;
    std::string ExplainAnalyzeSql(std::string_view sql) const;
    std::string DumpPlanJson(std::string_view sql) const;
    SqlExecutionResult ExecutePlanJson(std::string_view json_str) const;

    /// Formats a SqlExecutionResult as an aligned ASCII table.
    static std::string FormatResult(const SqlExecutionResult& res, size_t max_rows = 100);

private:
    const catalog::Catalog& catalog_;
    size_t num_threads_{1};
    std::optional<calib::CostWeights> cost_weights_;
};

}  // namespace vec::sql
