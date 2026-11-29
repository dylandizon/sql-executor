#pragma once

#include <string>
#include <string_view>
#include <vector>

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
    explicit QueryEngine(const catalog::Catalog& catalog) : catalog_(catalog) {}

    SqlExecutionResult ExecuteSql(std::string_view sql) const;
    std::string ExplainSql(std::string_view sql) const;

    /// Formats a SqlExecutionResult as an aligned ASCII table.
    static std::string FormatResult(const SqlExecutionResult& res, size_t max_rows = 100);

private:
    const catalog::Catalog& catalog_;
};

}  // namespace vec::sql
