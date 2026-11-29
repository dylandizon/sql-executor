#include "vec/sql/engine.hpp"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <variant>

#include "opt/optimizer/optimizer.hpp"
#include "vec/calib/calibrated_optimizer.hpp"
#include "vec/exec/plan_lowering.hpp"
#include "vec/exec/plan_serializer.hpp"
#include "vec/sql/binder.hpp"
#include "vec/sql/parser.hpp"

namespace vec::sql {

namespace {

exec::LoweringHooks BuildHooks(const BoundQuery& bound) {
    exec::LoweringHooks hooks;
    for (const auto& pa : bound.pre_agg_exprs) {
        hooks.pre_agg_exprs.push_back(
            {pa.col_id, pa.expr, pa.custom_eval, pa.referenced_cols, pa.custom_type});
    }
    hooks.post_join_filters = bound.post_join_filters;
    hooks.fallback_agg = bound.fallback_agg;
    hooks.having_pred = bound.having_pred;
    hooks.post_project_exprs = bound.post_project_exprs;
    hooks.post_project_col_ids = bound.post_project_col_ids;
    return hooks;
}

std::string FormatScalar(const vector::ScalarValue& v) {
    if (std::holds_alternative<std::monostate>(v)) return "NULL";
    if (std::holds_alternative<int64_t>(v)) return std::to_string(std::get<int64_t>(v));
    if (std::holds_alternative<double>(v)) {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(4) << std::get<double>(v);
        return oss.str();
    }
    if (std::holds_alternative<bool>(v)) return std::get<bool>(v) ? "true" : "false";
    return std::get<vector::StringView>(v).ToString();
}

}  // namespace

void QueryEngine::LoadCostConfig(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("Failed to open cost config file: " + path);
    }
    std::ostringstream buf;
    buf << ifs.rdbuf();
    cost_weights_ = calib::DeserializeCostWeightsJson(buf.str());
}

SqlExecutionResult QueryEngine::ExecuteSql(std::string_view sql) const {
    auto stmt = ParseSql(sql);
    Binder binder(catalog_);
    auto bound = binder.Bind(stmt);

    auto opt_res = calib::OptimizeWithWeights(catalog_.OptCatalog(), bound.logical_plan,
                                              bound.required_props, cost_weights_);

    SqlExecutionResult res;
    res.column_names = std::move(bound.output_names);
    res.explain_text = exec::ExplainPlan(catalog_, bound.logical_plan, opt_res.best_plan);
    res.result =
        exec::ExecutePlan(catalog_, opt_res.best_plan, bound.limit, BuildHooks(bound),
                          num_threads_);
    return res;
}

std::string QueryEngine::ExplainSql(std::string_view sql) const {
    auto stmt = ParseSql(sql);
    Binder binder(catalog_);
    auto bound = binder.Bind(stmt);

    auto opt_res = calib::OptimizeWithWeights(catalog_.OptCatalog(), bound.logical_plan,
                                              bound.required_props, cost_weights_);
    return exec::ExplainPlan(catalog_, bound.logical_plan, opt_res.best_plan);
}

std::string QueryEngine::ExplainAnalyzeSql(std::string_view sql) const {
    auto stmt = ParseSql(sql);
    Binder binder(catalog_);
    auto bound = binder.Bind(stmt);

    auto opt_res = calib::OptimizeWithWeights(catalog_.OptCatalog(), bound.logical_plan,
                                              bound.required_props, cost_weights_);

    exec::PlanProfile profile;
    auto qr = exec::ExecutePlan(catalog_, opt_res.best_plan, bound.limit, BuildHooks(bound),
                                num_threads_, &profile);
    (void)qr;
    return exec::FormatExplainAnalyze(profile);
}

std::string QueryEngine::DumpPlanJson(std::string_view sql) const {
    auto stmt = ParseSql(sql);
    Binder binder(catalog_);
    auto bound = binder.Bind(stmt);

    auto opt_res = calib::OptimizeWithWeights(catalog_.OptCatalog(), bound.logical_plan,
                                              bound.required_props, cost_weights_);
    return exec::SerializePhysicalPlanJson(opt_res.best_plan, bound.output_names, bound.limit);
}

SqlExecutionResult QueryEngine::ExecutePlanJson(std::string_view json_str) const {
    auto dp = exec::DeserializePhysicalPlanJson(std::string(json_str));
    SqlExecutionResult res;
    res.column_names = std::move(dp.output_names);
    res.result = exec::ExecutePlan(catalog_, dp.plan, dp.limit, {}, num_threads_);
    return res;
}

std::string QueryEngine::FormatResult(const SqlExecutionResult& res, size_t max_rows) {
    const size_t ncols = res.column_names.size();
    const size_t nrows = std::min(res.result.TotalRows(), max_rows);

    std::vector<size_t> widths(ncols, 0);
    for (size_t c = 0; c < ncols; ++c) {
        widths[c] = res.column_names[c].size();
    }

    std::vector<std::vector<std::string>> cells(nrows, std::vector<std::string>(ncols));
    for (size_t r = 0; r < nrows; ++r) {
        for (size_t c = 0; c < ncols; ++c) {
            cells[r][c] = FormatScalar(res.result.GetValue(r, c));
            widths[c] = std::max(widths[c], cells[r][c].size());
        }
    }

    std::ostringstream out;
    auto print_sep = [&]() {
        out << "+";
        for (size_t c = 0; c < ncols; ++c) {
            out << std::string(widths[c] + 2, '-') << "+";
        }
        out << "\n";
    };

    print_sep();
    out << "|";
    for (size_t c = 0; c < ncols; ++c) {
        out << " " << std::left << std::setw(static_cast<int>(widths[c])) << res.column_names[c]
            << " |";
    }
    out << "\n";
    print_sep();

    for (size_t r = 0; r < nrows; ++r) {
        out << "|";
        for (size_t c = 0; c < ncols; ++c) {
            out << " " << std::left << std::setw(static_cast<int>(widths[c])) << cells[r][c]
                << " |";
        }
        out << "\n";
    }
    print_sep();
    out << "(" << res.result.TotalRows() << " row" << (res.result.TotalRows() == 1 ? "" : "s")
        << ")\n";
    return out.str();
}

}  // namespace vec::sql
