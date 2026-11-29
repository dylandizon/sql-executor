#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "vec/sql/engine.hpp"

namespace vec::sql {

struct TpchQuerySpec {
    std::string name;
    std::string sql;
};

struct TpchBenchmarkRow {
    std::string name;
    bool ok{false};
    size_t row_count{0};
    double elapsed_ms{0.0};
    std::string sample_value;
    std::string status_detail;
};

/// Returns the 10 supported TPC-H queries (Q1, Q3, Q5, Q6, Q9, Q10, Q12, Q14, Q18, Q19).
const std::vector<TpchQuerySpec>& GetTpchQueries();

/// Runs all supported TPC-H queries against `engine`, validating execution results.
std::vector<TpchBenchmarkRow> RunTpchBenchmark(const QueryEngine& engine,
                                               bool validate_replay = false);

/// Formats the TPC-H benchmark results into an aligned ASCII table.
std::string FormatTpchBenchmarkTable(const std::vector<TpchBenchmarkRow>& rows);

}  // namespace vec::sql
