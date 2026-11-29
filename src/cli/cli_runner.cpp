#include "vec/cli/cli_runner.hpp"

#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "vec/calib/calibrator.hpp"
#include "vec/calib/correlation.hpp"
#include "vec/calib/cost_fitter.hpp"
#include "vec/sql/tpch_benchmark.hpp"
#include "vec/storage/loader.hpp"

namespace vec::cli {

namespace {

std::string Trim(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}

std::pair<std::string, std::string> SplitFirstArgAndRest(std::string_view sv) {
    std::string trimmed = Trim(sv);
    if (trimmed.empty()) return {"", ""};

    if (trimmed.front() == '"' || trimmed.front() == '\'') {
        const char quote = trimmed.front();
        const size_t close = trimmed.find(quote, 1);
        if (close == std::string::npos) {
            throw std::runtime_error("Unterminated quoted path");
        }
        return {trimmed.substr(1, close - 1), Trim(std::string_view(trimmed).substr(close + 1))};
    }

    size_t pos = 0;
    while (pos < trimmed.size() && !std::isspace(static_cast<unsigned char>(trimmed[pos]))) {
        ++pos;
    }
    return {trimmed.substr(0, pos), Trim(std::string_view(trimmed).substr(pos))};
}

}  // namespace

void CliRunner::PrintHelp(std::ostream& out) {
    out << "Commands:\n"
        << "  .load <dir>              Load TPC-H .tbl files from directory\n"
        << "  .analyze                 Compute statistics and sync optimizer catalog\n"
        << "  .explain <sql>           Print logical and physical plans\n"
        << "  .explain_analyze <sql>   Execute SQL and print operator-level telemetry\n"
        << "  .dump_plan <file> <sql>  Optimize SQL and write physical plan JSON to file\n"
        << "  .replay_plan <file>      Load physical plan JSON from file and execute it\n"
        << "  .benchmark tpch          Run supported TPC-H queries and print timing table\n"
        << "  .calibrate               Run isolated operator calibration microbenchmarks\n"
        << "  .calibrate_fit [<file>]  Run calibration, fit CostModel weights, emit JSON\n"
        << "  .calibrate_report        Compare default vs. calibrated cost-ranking correlation\n"
        << "  .load_cost_config <file> Load calibrated CostModel JSON into QueryEngine\n"
        << "  .threads <N>             Set worker thread count (0 = hardware_concurrency)\n"
        << "  .tables                  List registered tables and row counts\n"
        << "  .help                    Show this help message\n"
        << "  .quit / .exit            Exit CLI\n"
        << "  <sql>;                   Execute SQL query\n";
}

bool CliRunner::HandleLine(const std::string& raw, std::ostream& out) {
    std::string line = Trim(raw);
    if (line.empty()) return true;
    if (line == ".quit" || line == ".exit") return false;
    if (line == ".help") {
        PrintHelp(out);
        return true;
    }
    if (line.rfind(".load ", 0) == 0) {
        std::string dir = Trim(std::string_view(line).substr(6));
        auto tables = storage::LoadTpchDirectory(dir);
        for (auto& [name, tbl] : tables) {
            if (!catalog_.FindTable(name).has_value()) {
                catalog_.RegisterTable(tbl);
                out << "Loaded " << name << " (" << tbl->RowCount() << " rows)\n";
            }
        }
        return true;
    }
    if (line == ".analyze") {
        catalog_.AnalyzeAll();
        out << "Analyzed " << catalog_.TableCount() << " table(s).\n";
        return true;
    }
    if (line.rfind(".threads ", 0) == 0) {
        size_t n = static_cast<size_t>(std::stoull(Trim(std::string_view(line).substr(9))));
        engine_.SetNumThreads(n);
        out << "Thread count set to " << engine_.NumThreads() << ".\n";
        return true;
    }
    if (line == ".tables") {
        for (uint32_t i = 0; i < catalog_.TableCount(); ++i) {
            const auto& te = catalog_.GetTable(catalog::TableHandle{i});
            out << te.table->Name() << " (" << te.table->RowCount() << " rows)\n";
        }
        return true;
    }
    if (line.rfind(".explain_analyze ", 0) == 0) {
        out << engine_.ExplainAnalyzeSql(std::string_view(line).substr(17));
        return true;
    }
    if (line.rfind(".explain ", 0) == 0) {
        out << engine_.ExplainSql(std::string_view(line).substr(9));
        return true;
    }
    if (line == ".benchmark tpch") {
        auto rows = sql::RunTpchBenchmark(engine_);
        out << sql::FormatTpchBenchmarkTable(rows);
        return true;
    }
    if (line.rfind(".benchmark", 0) == 0) {
        throw std::runtime_error("Usage: .benchmark tpch");
    }
    if (line == ".calibrate") {
        auto samples = calib::RunCalibrationSweep();
        out << calib::FormatCalibrationTable(samples);
        return true;
    }
    if (line == ".calibrate_fit" || line.rfind(".calibrate_fit ", 0) == 0) {
        const std::string arg = (line.size() > 14) ? Trim(std::string_view(line).substr(15)) : "";
        auto [file_path, extra] = SplitFirstArgAndRest(arg);
        if (!extra.empty()) {
            throw std::runtime_error("Usage: .calibrate_fit [<file>]");
        }
        auto samples = calib::RunCalibrationSweep();
        auto fit = calib::FitCostWeights(samples);
        const std::string json_str = calib::SerializeCostWeightsJson(fit.weights, &fit);
        if (!file_path.empty()) {
            std::ofstream ofs(file_path, std::ios::binary | std::ios::trunc);
            if (!ofs) throw std::runtime_error("Failed to open output file: " + file_path);
            ofs << json_str << "\n";
            out << "Wrote calibrated CostModel JSON to " << file_path
                << " (R^2=" << fit.r_squared << ")\n";
        } else {
            out << json_str << "\n";
        }
        return true;
    }
    if (line == ".calibrate_report") {
        auto report = calib::EvaluateCostCorrelation();
        out << calib::FormatCorrelationReport(report);
        return true;
    }
    if (line.rfind(".load_cost_config ", 0) == 0) {
        auto [file_path, extra] = SplitFirstArgAndRest(std::string_view(line).substr(18));
        if (file_path.empty() || !extra.empty()) {
            throw std::runtime_error("Usage: .load_cost_config <file>");
        }
        engine_.LoadCostConfig(file_path);
        out << "Loaded calibrated CostModel config from " << file_path << "\n";
        return true;
    }
    if (line.rfind(".dump_plan ", 0) == 0) {
        auto [file_path, sql] = SplitFirstArgAndRest(std::string_view(line).substr(11));
        if (file_path.empty() || sql.empty()) {
            throw std::runtime_error("Usage: .dump_plan <file> <sql>");
        }
        const std::string json_str = engine_.DumpPlanJson(sql);
        std::ofstream ofs(file_path, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            throw std::runtime_error("Failed to open output file: " + file_path);
        }
        ofs.write(json_str.data(), static_cast<std::streamsize>(json_str.size()));
        if (!ofs) {
            throw std::runtime_error("Failed to write plan JSON to: " + file_path);
        }
        out << "Wrote plan JSON (" << json_str.size() << " bytes) to " << file_path << "\n";
        return true;
    }
    if (line.rfind(".replay_plan ", 0) == 0) {
        auto [file_path, extra] = SplitFirstArgAndRest(std::string_view(line).substr(13));
        if (file_path.empty() || !extra.empty()) {
            throw std::runtime_error("Usage: .replay_plan <file>");
        }
        std::ifstream ifs(file_path, std::ios::binary);
        if (!ifs) {
            throw std::runtime_error("Failed to open plan JSON file: " + file_path);
        }
        std::ostringstream buf;
        buf << ifs.rdbuf();
        auto res = engine_.ExecutePlanJson(buf.str());
        out << sql::QueryEngine::FormatResult(res);
        return true;
    }

    auto res = engine_.ExecuteSql(line);
    out << sql::QueryEngine::FormatResult(res);
    return true;
}

}  // namespace vec::cli
